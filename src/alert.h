// Copyright (c) 2010 Satoshi Nakamoto
// Copyright (c) 2009-2016 The Bitcoin Core developers
// Copyright (c) 2014-2026 The Dobbscoin Developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_ALERT_H
#define BITCOIN_ALERT_H

#include <serialize.h>
#include <uint256.h>

#include <cstdint>
#include <set>
#include <string>
#include <utility>
#include <vector>

class CConnman;
class CNode;

/**
 * (BOB) network alerts.
 *
 * The signed "alert" P2P message of the (BOB) 0.14 line (Bitcoin Core's pre-0.13
 * alert system), kept wire-compatible so EndTimes and 0.14 nodes relay each
 * other's alerts. An alert is a serialized CUnsignedAlert (vchMsg) plus a DER
 * ECDSA signature (vchSig) over Hash(vchMsg) by the chain's alert key
 * (CChainParams::AlertKey()). Alerts carry no consensus meaning: they are a
 * status-bar message, -alertnotify, and a line in getnetworkinfo "warnings".
 *
 * Nodes never sign alerts. Signing happens offline (contrib/alert/signalert.py);
 * a node only verifies, stores, displays and relays them.
 */

/** Largest "alert" message payload accepted from a peer or from submitalert. */
static const unsigned int MAX_ALERT_SIZE = 8192;
/** Most alerts held at once; further alerts are refused until some expire. */
static const size_t MAX_ALERTS_KEPT = 256;
/** The only text an nID == INT_MAX ("final") alert may carry. */
extern const char* const FINAL_ALERT_TEXT;

class CUnsignedAlert
{
public:
    int nVersion;
    int64_t nRelayUntil;      // when newer nodes stop relaying to newer nodes
    int64_t nExpiration;
    int nID;
    int nCancel;
    std::set<int> setCancel;
    int nMinVer;              // lowest protocol version inclusive
    int nMaxVer;              // highest protocol version inclusive
    std::set<std::string> setSubVer;  // empty matches all
    int nPriority;

    // Actions
    std::string strComment;
    std::string strStatusBar;
    std::string strReserved;

    CUnsignedAlert() { SetNull(); }

    SERIALIZE_METHODS(CUnsignedAlert, obj)
    {
        READWRITE(obj.nVersion, obj.nRelayUntil, obj.nExpiration, obj.nID, obj.nCancel, obj.setCancel,
                  obj.nMinVer, obj.nMaxVer, obj.setSubVer, obj.nPriority);
        READWRITE(LIMITED_STRING(obj.strComment, 65536), LIMITED_STRING(obj.strStatusBar, 256),
                  LIMITED_STRING(obj.strReserved, 256));
    }

    void SetNull();
    std::string ToString() const;
};

/** An alert is a serialized CUnsignedAlert and a signature over it. */
class CAlert : public CUnsignedAlert
{
public:
    std::vector<unsigned char> vchMsg;
    std::vector<unsigned char> vchSig;

    CAlert() { SetNull(); }

    SERIALIZE_METHODS(CAlert, obj) { READWRITE(obj.vchMsg, obj.vchSig); }

    void SetNull();
    bool IsNull() const;
    uint256 GetHash() const;
    bool IsInEffect() const;
    bool Cancels(const CAlert& alert) const;
    bool AppliesTo(int nVersionIn, const std::string& strSubVerIn) const;
    bool AppliesToMe() const;

    /** Check vchSig against the given public key (the chain's alert key). */
    bool CheckSignature(const std::vector<unsigned char>& alertKey) const;
    /** Fill the CUnsignedAlert fields from vchMsg. False if vchMsg does not parse. */
    bool UnpackPayload();
    /** True if this is an nID == INT_MAX alert that does not have the fixed final-alert form. */
    bool IsMalformedFinalAlert() const;
};

enum class AlertResult {
    ACCEPTED,       //!< valid, new, stored (and relayed by the caller)
    DUPLICATE,      //!< already held; nothing to do
    NO_KEY,         //!< this chain has no alert key: alerts are off
    TOO_LARGE,      //!< payload over MAX_ALERT_SIZE
    BAD_SIGNATURE,  //!< does not verify against the chain's alert key
    MALFORMED,      //!< signed payload does not parse
    NOT_IN_EFFECT,  //!< validly signed but already expired
    BAD_FINAL,      //!< nID == INT_MAX without the fixed final-alert form
    CANCELLED,      //!< validly signed but cancelled by an alert we hold
    FULL,           //!< MAX_ALERTS_KEPT reached
};

std::string AlertResultString(AlertResult r);

/**
 * Verify and store an alert. On ACCEPTED the alert's fields are unpacked, any
 * alerts it cancels are dropped, and if it applies to this node the UI is told
 * and -alertnotify runs (in a detached thread when fThread).
 */
AlertResult ProcessAlert(CAlert& alert, bool fThread = true);

/** Send one alert to one peer if the peer has not seen it and it should get it. */
bool RelayAlertTo(const CAlert& alert, CNode& node, CConnman& connman);
/** Send one alert to every eligible peer. Returns how many peers it was sent to. */
int RelayAlert(const CAlert& alert, CConnman& connman);
/** Send every held alert to a newly connected peer. */
void RelayAlertsTo(CNode& node, CConnman& connman);
/** Record that a peer already has this alert (it sent it to us). */
void MarkAlertKnown(CNode& node, const uint256& hash);

/** Copy of every held alert, highest priority first. */
std::vector<CAlert> GetAlerts();
/** Drop expired alerts; tells the UI if anything went. */
void ExpireAlerts();
/** Forget every alert (unit tests). */
void ClearAlerts();
/** Hook the alerts into GetWarnings(). Called once at startup. */
void RegisterAlertWarnings();

#endif // BITCOIN_ALERT_H
