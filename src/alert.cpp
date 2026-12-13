// Copyright (c) 2010 Satoshi Nakamoto
// Copyright (c) 2009-2016 The Bitcoin Core developers
// Copyright (c) 2014-2026 The Dobbscoin Developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <alert.h>

#include <chainparams.h>
#include <clientversion.h>
#include <hash.h>
#include <logging.h>
#include <net.h>
#include <netmessagemaker.h>
#include <node/ui_interface.h>
#include <protocol.h>
#include <pubkey.h>
#include <streams.h>
#include <sync.h>
#include <timedata.h>
#include <tinyformat.h>
#include <util/strencodings.h>
#include <util/system.h>
#include <version.h>
#include <warnings.h>

#include <algorithm>
#include <limits>
#include <map>
#include <thread>

#include <boost/algorithm/string/replace.hpp>

const char* const FINAL_ALERT_TEXT = "URGENT: Alert key compromised, upgrade required";

static Mutex g_alerts_mutex;
static std::map<uint256, CAlert> g_alerts GUARDED_BY(g_alerts_mutex);

void CUnsignedAlert::SetNull()
{
    nVersion = 1;
    nRelayUntil = 0;
    nExpiration = 0;
    nID = 0;
    nCancel = 0;
    setCancel.clear();
    nMinVer = 0;
    nMaxVer = 0;
    setSubVer.clear();
    nPriority = 0;

    strComment.clear();
    strStatusBar.clear();
    strReserved.clear();
}

std::string CUnsignedAlert::ToString() const
{
    std::string strSetCancel;
    for (int n : setCancel) strSetCancel += strprintf("%d ", n);
    std::string strSetSubVer;
    for (const std::string& str : setSubVer) strSetSubVer += "\"" + str + "\" ";
    return strprintf(
        "CAlert(\n"
        "    nVersion     = %d\n"
        "    nRelayUntil  = %d\n"
        "    nExpiration  = %d\n"
        "    nID          = %d\n"
        "    nCancel      = %d\n"
        "    setCancel    = %s\n"
        "    nMinVer      = %d\n"
        "    nMaxVer      = %d\n"
        "    setSubVer    = %s\n"
        "    nPriority    = %d\n"
        "    strComment   = \"%s\"\n"
        "    strStatusBar = \"%s\"\n"
        ")\n",
        nVersion, nRelayUntil, nExpiration, nID, nCancel, strSetCancel, nMinVer, nMaxVer, strSetSubVer,
        nPriority, SanitizeString(strComment), SanitizeString(strStatusBar));
}

void CAlert::SetNull()
{
    CUnsignedAlert::SetNull();
    vchMsg.clear();
    vchSig.clear();
}

bool CAlert::IsNull() const
{
    return (nExpiration == 0);
}

uint256 CAlert::GetHash() const
{
    return Hash(vchMsg);
}

bool CAlert::IsInEffect() const
{
    return (GetAdjustedTime() < nExpiration);
}

bool CAlert::Cancels(const CAlert& alert) const
{
    if (!IsInEffect()) return false;
    return (alert.nID <= nCancel || setCancel.count(alert.nID));
}

bool CAlert::AppliesTo(int nVersionIn, const std::string& strSubVerIn) const
{
    return (IsInEffect() &&
            nMinVer <= nVersionIn && nVersionIn <= nMaxVer &&
            (setSubVer.empty() || setSubVer.count(strSubVerIn)));
}

bool CAlert::AppliesToMe() const
{
    // Same yardstick as the 0.14 line: our protocol version and our user agent.
    const std::string subver = strSubVersion.empty() ?
        FormatSubVersion(CLIENT_NAME, CLIENT_VERSION, std::vector<std::string>()) : strSubVersion;
    return AppliesTo(PROTOCOL_VERSION, subver);
}

bool CAlert::CheckSignature(const std::vector<unsigned char>& alertKey) const
{
    if (alertKey.empty()) return false;
    CPubKey key(alertKey);
    if (!key.IsFullyValid()) return false;
    return key.Verify(Hash(vchMsg), vchSig);
}

bool CAlert::UnpackPayload()
{
    try {
        // Unserializing may not read the whole buffer if the alert is from a
        // newer alert version; the signed bytes are relayed as they are.
        CDataStream sMsg(vchMsg, SER_NETWORK, PROTOCOL_VERSION);
        sMsg >> static_cast<CUnsignedAlert&>(*this);
    } catch (const std::exception&) {
        return false;
    }
    return true;
}

bool CAlert::IsMalformedFinalAlert() const
{
    // nID == INT_MAX is reserved for the case where the alert key is
    // compromised. It must have the fixed text, never expire, apply to all
    // versions and cancel every earlier alert, so that someone holding a
    // stolen key cannot send an "all is well" alert that can't be overridden.
    const int maxInt = std::numeric_limits<int>::max();
    if (nID != maxInt) return false;
    return !(nExpiration == maxInt &&
             nCancel == (maxInt - 1) &&
             nMinVer == 0 &&
             nMaxVer == maxInt &&
             setSubVer.empty() &&
             nPriority == maxInt &&
             strStatusBar == FINAL_ALERT_TEXT);
}

std::string AlertResultString(AlertResult r)
{
    switch (r) {
    case AlertResult::ACCEPTED: return "accepted";
    case AlertResult::DUPLICATE: return "duplicate";
    case AlertResult::NO_KEY: return "alerts disabled on this chain";
    case AlertResult::TOO_LARGE: return "too large";
    case AlertResult::BAD_SIGNATURE: return "bad signature";
    case AlertResult::MALFORMED: return "malformed payload";
    case AlertResult::NOT_IN_EFFECT: return "expired";
    case AlertResult::BAD_FINAL: return "malformed final alert";
    case AlertResult::CANCELLED: return "cancelled";
    case AlertResult::FULL: return "alert store full";
    }
    return "unknown";
}

static void AlertNotifyCommand(const std::string& strMessage, bool fThread)
{
#if HAVE_SYSTEM
    std::string strCmd = gArgs.GetArg("-alertnotify", "");
    if (strCmd.empty()) return;

    // Alert text should be plain ascii coming from a trusted source, but to
    // be safe we first strip anything not in safeChars, then add single quotes around
    // the whole string before passing it to the shell:
    std::string singleQuote("'");
    std::string safeStatus = SanitizeString(strMessage);
    safeStatus = singleQuote + safeStatus + singleQuote;
    boost::replace_all(strCmd, "%s", safeStatus);

    if (fThread) {
        std::thread t(runCommand, strCmd);
        t.detach(); // thread runs free
    } else {
        runCommand(strCmd);
    }
#endif
}

AlertResult ProcessAlert(CAlert& alert, bool fThread)
{
    const std::vector<unsigned char>& alertKey = Params().AlertKey();
    if (alertKey.empty()) return AlertResult::NO_KEY;
    if (alert.vchMsg.size() + alert.vchSig.size() > MAX_ALERT_SIZE) return AlertResult::TOO_LARGE;

    const uint256 hash = alert.GetHash();
    {
        // Already held: hand back the held (verified, unpacked) copy so the
        // caller can still relay it to peers that lack it.
        LOCK(g_alerts_mutex);
        auto it = g_alerts.find(hash);
        if (it != g_alerts.end()) {
            alert = it->second;
            return AlertResult::DUPLICATE;
        }
    }
    if (!alert.CheckSignature(alertKey)) return AlertResult::BAD_SIGNATURE;
    if (!alert.UnpackPayload()) return AlertResult::MALFORMED;
    if (!alert.IsInEffect()) return AlertResult::NOT_IN_EFFECT;
    if (alert.IsMalformedFinalAlert()) return AlertResult::BAD_FINAL;

    bool fChanged = false;
    bool fAppliesToMe = false;
    AlertResult result = AlertResult::ACCEPTED;
    {
        LOCK(g_alerts_mutex);
        auto it = g_alerts.find(hash);
        if (it != g_alerts.end()) {
            alert = it->second;
            return AlertResult::DUPLICATE;
        }

        // Cancel previous alerts, and drop expired ones while we are here.
        for (auto mi = g_alerts.begin(); mi != g_alerts.end();) {
            const CAlert& held = mi->second;
            if (alert.Cancels(held)) {
                LogPrint(BCLog::NET, "alert: cancelling alert %d\n", held.nID);
                mi = g_alerts.erase(mi);
                fChanged = true;
            } else if (!held.IsInEffect()) {
                LogPrint(BCLog::NET, "alert: expiring alert %d\n", held.nID);
                mi = g_alerts.erase(mi);
                fChanged = true;
            } else {
                ++mi;
            }
        }

        // Has this alert already been cancelled?
        for (const auto& item : g_alerts) {
            if (item.second.Cancels(alert)) {
                LogPrint(BCLog::NET, "alert: alert %d already cancelled by %d\n", alert.nID, item.second.nID);
                result = AlertResult::CANCELLED;
                break;
            }
        }
        if (result == AlertResult::ACCEPTED && g_alerts.size() >= MAX_ALERTS_KEPT) {
            result = AlertResult::FULL;
        }
        if (result == AlertResult::ACCEPTED) {
            g_alerts.emplace(hash, alert);
            fAppliesToMe = alert.AppliesToMe();
        }
    }

    if (fChanged || fAppliesToMe) uiInterface.NotifyAlertChanged();
    if (result != AlertResult::ACCEPTED) return result;

    if (fAppliesToMe) AlertNotifyCommand(alert.strStatusBar, fThread);
    LogPrintf("alert: accepted alert %d (%s), AppliesToMe()=%d: \"%s\"\n", alert.nID, hash.ToString(),
              fAppliesToMe, SanitizeString(alert.strStatusBar));
    return AlertResult::ACCEPTED;
}

void MarkAlertKnown(CNode& node, const uint256& hash)
{
    LOCK(node.m_alerts_known_mutex);
    node.m_alerts_known.insert(hash);
}

bool RelayAlertTo(const CAlert& alert, CNode& node, CConnman& connman)
{
    if (!alert.IsInEffect()) return false;
    // Only to peers that finished the handshake, and only on full-relay
    // connections (as with addr and tx): not feelers, block-relay-only or
    // addr-fetch connections.
    if (node.nVersion == 0 || !node.fSuccessfullyConnected || node.fDisconnect) return false;
    if (node.IsBlockOnlyConn() || node.IsFeelerConn() || node.IsAddrFetchConn()) return false;

    std::string subver;
    {
        LOCK(node.cs_SubVer);
        subver = node.cleanSubVer;
    }
    if (!(alert.AppliesTo(node.nVersion, subver) || alert.AppliesToMe() || GetAdjustedTime() < alert.nRelayUntil)) {
        return false;
    }
    {
        // Once per alert per peer.
        LOCK(node.m_alerts_known_mutex);
        if (!node.m_alerts_known.insert(alert.GetHash()).second) return false;
    }
    connman.PushMessage(&node, CNetMsgMaker(node.GetCommonVersion()).Make(NetMsgType::ALERT, alert));
    return true;
}

int RelayAlert(const CAlert& alert, CConnman& connman)
{
    int sent = 0;
    connman.ForEachNode([&](CNode* pnode) {
        if (RelayAlertTo(alert, *pnode, connman)) ++sent;
    });
    return sent;
}

std::vector<CAlert> GetAlerts()
{
    std::vector<CAlert> ret;
    {
        LOCK(g_alerts_mutex);
        for (const auto& item : g_alerts) ret.push_back(item.second);
    }
    std::stable_sort(ret.begin(), ret.end(), [](const CAlert& a, const CAlert& b) {
        return a.nPriority > b.nPriority;
    });
    return ret;
}

void RelayAlertsTo(CNode& node, CConnman& connman)
{
    for (const CAlert& alert : GetAlerts()) RelayAlertTo(alert, node, connman);
}

void ExpireAlerts()
{
    bool fChanged = false;
    {
        LOCK(g_alerts_mutex);
        for (auto mi = g_alerts.begin(); mi != g_alerts.end();) {
            if (!mi->second.IsInEffect()) {
                LogPrint(BCLog::NET, "alert: expiring alert %d\n", mi->second.nID);
                mi = g_alerts.erase(mi);
                fChanged = true;
            } else {
                ++mi;
            }
        }
    }
    if (fChanged) uiInterface.NotifyAlertChanged();
}

void ClearAlerts()
{
    LOCK(g_alerts_mutex);
    g_alerts.clear();
}

/** Status-bar text as shown: one line, no markup (the GUI label renders rich text). */
static std::string AlertDisplayText(const std::string& in)
{
    std::string out;
    out.reserve(in.size());
    for (unsigned char c : in) {
        if (c == '<' || c == '>') continue;
        out.push_back((c < 0x20 || c == 0x7f) ? ' ' : static_cast<char>(c));
    }
    return out;
}

void RegisterAlertWarnings()
{
    SetAlertWarningsProvider([] {
        std::vector<std::pair<int, std::string>> ret;
        for (const CAlert& alert : GetAlerts()) {
            if (alert.AppliesToMe()) ret.emplace_back(alert.nPriority, AlertDisplayText(alert.strStatusBar));
        }
        return ret;
    });
}
