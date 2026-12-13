// Copyright (c) 2013-2016 The Bitcoin Core developers
// Copyright (c) 2014-2026 The Dobbscoin Developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// Unit tests for the (BOB) network alert system (alert.h).

#include <alert.h>
#include <chainparams.h>
#include <clientversion.h>
#include <fs.h>
#include <hash.h>
#include <key.h>
#include <net.h>
#include <pubkey.h>
#include <streams.h>
#include <util/strencodings.h>
#include <util/system.h>
#include <util/translation.h>
#include <version.h>
#include <warnings.h>

#include <test/util/setup_common.h>

#include <fstream>
#include <limits>

#include <boost/test/unit_test.hpp>

// Regtest alert private key. Test-only: regtest alerts are worth nothing, and
// this key is public here and in test/functional/feature_alert_bob.py.
static const char* REGTEST_ALERT_PRIVKEY = "1556b715236dfe20c99983f1b988f7c5b76dc7e14cb8b4436e082fb2e99b433c";
// Some other key (not the chain's): alerts signed with it must be refused.
static const char* WRONG_PRIVKEY = "0000000000000000000000000000000000000000000000000000000000000077";

// Bitcoin Core's "final alert" (Bitcoin's alert key, nID INT_MAX), the message
// 0.21 used to push to old peers. Signed in 2016 with the pre-0.13 alert
// format, so it pins the wire format the (BOB) 0.14 line also uses.
static const char* BITCOIN_FINAL_ALERT = "60010000000000000000000000ffffff7f00000000ffffff7ffeffff7f01ffffff7f00000000ffffff7f00ffffff7f002f555247454e543a20416c657274206b657920636f6d70726f6d697365642c2075706772616465207265717569726564004630440220653febd6410f470f6bae11cad19c48413becb1ac2c17f908fd0fd53bdc3abd5202206d0e9c96fe88d4a0f01ed9dedae2b6f9e00da94cad0fecaae66ecf689bf71b50";
static const char* BITCOIN_ALERT_PUBKEY = "04fc9702847840aaf195de8442ebecedf5b095cdbb9bc716bda9110971b28a49e0ead8564ff0db22209e0374782c093bb899692d524e9d6a6956e7c5ecbcd68284";

static const int64_t NOW = 1765000000;

namespace {
struct AlertTestingSetup : public BasicTestingSetup {
    AlertTestingSetup() : BasicTestingSetup(CBaseChainParams::REGTEST)
    {
        ClearAlerts();
        RegisterAlertWarnings();
        SetMockTime(NOW);
    }
    ~AlertTestingSetup()
    {
        ClearAlerts();
        SetAlertWarningsProvider(nullptr);
        SetMockTime(0);
        gArgs.ForceSetArg("-alertnotify", "");
    }
};

CUnsignedAlert BaseAlert()
{
    CUnsignedAlert a;
    a.nRelayUntil = NOW + 60;
    a.nExpiration = NOW + 24 * 60 * 60;
    a.nID = 1;
    a.nCancel = 0;
    a.nMinVer = 0;
    a.nMaxVer = 999001;
    a.nPriority = 1;
    a.strComment = "Alert comment";
    a.strStatusBar = "Alert 1";
    return a;
}

CAlert Sign(const CUnsignedAlert& u, const char* privhex = REGTEST_ALERT_PRIVKEY)
{
    CAlert alert;
    static_cast<CUnsignedAlert&>(alert) = u;
    CDataStream ss(SER_NETWORK, PROTOCOL_VERSION);
    ss << u;
    alert.vchMsg.assign(ss.begin(), ss.end());
    const std::vector<unsigned char> priv = ParseHex(privhex);
    CKey key;
    key.Set(priv.begin(), priv.end(), false);
    BOOST_REQUIRE(key.IsValid());
    BOOST_REQUIRE(key.Sign(Hash(alert.vchMsg), alert.vchSig));
    return alert;
}

// What a node receiving the alert from the wire sees: only vchMsg/vchSig.
CAlert OverTheWire(const CAlert& in)
{
    CDataStream ss(SER_NETWORK, PROTOCOL_VERSION);
    ss << in;
    CAlert out;
    ss >> out;
    BOOST_REQUIRE(ss.empty());
    return out;
}

AlertResult Submit(const CAlert& a)
{
    CAlert copy = OverTheWire(a);
    return ProcessAlert(copy, false);
}
} // namespace

BOOST_FIXTURE_TEST_SUITE(alert_tests, AlertTestingSetup)

BOOST_AUTO_TEST_CASE(alert_keys)
{
    // Mainnet and testnet keys are the 0.14 line's; regtest has its own test key.
    const auto main = CreateChainParams(gArgs, CBaseChainParams::MAIN);
    const auto test = CreateChainParams(gArgs, CBaseChainParams::TESTNET);
    const auto signet = CreateChainParams(gArgs, CBaseChainParams::SIGNET);
    BOOST_CHECK_EQUAL(HexStr(main->AlertKey()), "0462c75c92104a819d251049c47bfe03f78320af2acf7598f315ef152ec9001ff7f4cc48bc6b53c746e02d83d376614066063b819aa3d3dfaa6050ef39ca761af8");
    BOOST_CHECK_EQUAL(HexStr(test->AlertKey()), "048abf4042cd25ae93ba2a1a9e9e71a41640515c396a94fc4ab902e692683282f28e6697dcdb6fce14acad407213131a941e3f720a203e0fffc5b1c79fe02a2e84");
    BOOST_CHECK(signet->AlertKey().empty());
    BOOST_CHECK(CPubKey(main->AlertKey()).IsFullyValid());
    BOOST_CHECK(CPubKey(test->AlertKey()).IsFullyValid());

    const std::vector<unsigned char> priv = ParseHex(REGTEST_ALERT_PRIVKEY);
    CKey key;
    key.Set(priv.begin(), priv.end(), false);
    BOOST_CHECK_EQUAL(HexStr(key.GetPubKey()), HexStr(Params().AlertKey()));
    BOOST_CHECK(Params().AlertKey() != main->AlertKey());
}

BOOST_AUTO_TEST_CASE(alert_wire_format)
{
    // A real pre-0.13 alert decodes, verifies against the key that signed it,
    // and re-serializes byte for byte.
    CDataStream ss(ParseHex(BITCOIN_FINAL_ALERT), SER_NETWORK, PROTOCOL_VERSION);
    CAlert alert;
    ss >> alert;
    BOOST_CHECK(ss.empty());
    BOOST_CHECK(alert.CheckSignature(ParseHex(BITCOIN_ALERT_PUBKEY)));
    BOOST_CHECK(alert.UnpackPayload());
    const int maxInt = std::numeric_limits<int>::max();
    BOOST_CHECK_EQUAL(alert.nVersion, 1);
    BOOST_CHECK_EQUAL(alert.nID, maxInt);
    BOOST_CHECK_EQUAL(alert.nCancel, maxInt - 1);
    BOOST_CHECK_EQUAL(alert.nExpiration, maxInt);
    BOOST_CHECK_EQUAL(alert.nPriority, maxInt);
    BOOST_CHECK_EQUAL(alert.strStatusBar, FINAL_ALERT_TEXT);
    BOOST_CHECK(!alert.IsMalformedFinalAlert());
    CDataStream again(SER_NETWORK, PROTOCOL_VERSION);
    again << alert;
    BOOST_CHECK_EQUAL(HexStr(std::vector<unsigned char>(again.begin(), again.end())), BITCOIN_FINAL_ALERT);
    CDataStream payload(SER_NETWORK, PROTOCOL_VERSION);
    payload << static_cast<const CUnsignedAlert&>(alert);
    BOOST_CHECK(std::vector<unsigned char>(payload.begin(), payload.end()) == alert.vchMsg);

    // It is Bitcoin's: no (BOB) node accepts it, on any chain.
    BOOST_CHECK(!alert.CheckSignature(Params().AlertKey()));
    BOOST_CHECK(!alert.CheckSignature(CreateChainParams(gArgs, CBaseChainParams::MAIN)->AlertKey()));
    BOOST_CHECK(!alert.CheckSignature(CreateChainParams(gArgs, CBaseChainParams::TESTNET)->AlertKey()));
    BOOST_CHECK(ProcessAlert(alert, false) == AlertResult::BAD_SIGNATURE);
    BOOST_CHECK(GetAlerts().empty());

    // Field order of CUnsignedAlert, spelled out (as the 0.14 line writes it).
    CUnsignedAlert u = BaseAlert();
    u.setCancel = {7, 9};
    u.setSubVer = {"/A:1/"};
    CDataStream f(SER_NETWORK, PROTOCOL_VERSION);
    f << u;
    BOOST_CHECK_EQUAL(HexStr(std::vector<unsigned char>(f.begin(), f.end())),
        "01000000"                  // nVersion
        "7cc3336900000000"          // nRelayUntil
        "c014356900000000"          // nExpiration
        "01000000"                  // nID
        "00000000"                  // nCancel
        "02" "07000000" "09000000"  // setCancel
        "00000000"                  // nMinVer
        "593e0f00"                  // nMaxVer
        "01" "05" "2f413a312f"      // setSubVer
        "01000000"                  // nPriority
        "0d" "416c65727420636f6d6d656e74"  // strComment
        "07" "416c6572742031"       // strStatusBar
        "00");                      // strReserved
}

BOOST_AUTO_TEST_CASE(alert_applies)
{
    CUnsignedAlert u = BaseAlert();
    u.setSubVer = {"/EndTimes:0.1.0/"};
    CAlert a = OverTheWire(Sign(u));
    BOOST_CHECK(a.UnpackPayload());
    BOOST_CHECK(a.AppliesTo(0, "/EndTimes:0.1.0/"));
    BOOST_CHECK(a.AppliesTo(999001, "/EndTimes:0.1.0/"));
    BOOST_CHECK(!a.AppliesTo(999002, "/EndTimes:0.1.0/"));
    BOOST_CHECK(!a.AppliesTo(-1, "/EndTimes:0.1.0/"));
    BOOST_CHECK(!a.AppliesTo(70016, "/Dobbscoin:0.14.1/"));
    BOOST_CHECK(!a.AppliesTo(70016, ""));

    u.setSubVer.clear();
    a = Sign(u);
    BOOST_CHECK(a.AppliesTo(70005, "/Dobbscoin:0.14.1/"));
    BOOST_CHECK(a.AppliesToMe());
    SetMockTime(u.nExpiration);
    BOOST_CHECK(!a.IsInEffect());
    BOOST_CHECK(!a.AppliesToMe());
}

BOOST_AUTO_TEST_CASE(alert_process)
{
    CUnsignedAlert u = BaseAlert();
    const CAlert a1 = Sign(u);
    BOOST_CHECK(Submit(a1) == AlertResult::ACCEPTED);
    BOOST_CHECK(Submit(a1) == AlertResult::DUPLICATE);
    BOOST_CHECK_EQUAL(GetAlerts().size(), 1U);
    BOOST_CHECK_EQUAL(GetAlerts()[0].strStatusBar, "Alert 1");

    // Wrong key, tampered payload, truncated signature, junk payload.
    u.nID = 50;
    u.strStatusBar = "forged";
    BOOST_CHECK(Submit(Sign(u, WRONG_PRIVKEY)) == AlertResult::BAD_SIGNATURE);
    CAlert tampered = Sign(u);
    tampered.vchMsg.back() ^= 1;
    BOOST_CHECK(Submit(tampered) == AlertResult::BAD_SIGNATURE);
    CAlert shortsig = Sign(u);
    shortsig.vchSig.resize(shortsig.vchSig.size() - 1);
    BOOST_CHECK(Submit(shortsig) == AlertResult::BAD_SIGNATURE);
    CAlert junk;
    junk.vchMsg = {1, 2, 3};
    {
        const std::vector<unsigned char> priv = ParseHex(REGTEST_ALERT_PRIVKEY);
        CKey key;
        key.Set(priv.begin(), priv.end(), false);
        BOOST_REQUIRE(key.Sign(Hash(junk.vchMsg), junk.vchSig));
    }
    BOOST_CHECK(Submit(junk) == AlertResult::MALFORMED);
    BOOST_CHECK_EQUAL(GetAlerts().size(), 1U);

    // Too large.
    CAlert big = Sign(u);
    big.vchMsg.resize(MAX_ALERT_SIZE);
    BOOST_CHECK(Submit(big) == AlertResult::TOO_LARGE);

    // Already expired.
    u = BaseAlert();
    u.nID = 3;
    u.nExpiration = NOW - 1;
    BOOST_CHECK(Submit(Sign(u)) == AlertResult::NOT_IN_EFFECT);

    // The final-alert id needs the fixed form.
    const int maxInt = std::numeric_limits<int>::max();
    u = BaseAlert();
    u.nID = maxInt;
    u.strStatusBar = "Everything is fine, ignore older alerts";
    BOOST_CHECK(Submit(Sign(u)) == AlertResult::BAD_FINAL);
    BOOST_CHECK_EQUAL(GetAlerts().size(), 1U);
}

BOOST_AUTO_TEST_CASE(alert_cancel_and_expire)
{
    CUnsignedAlert u = BaseAlert();
    BOOST_CHECK(Submit(Sign(u)) == AlertResult::ACCEPTED);           // id 1
    u.nID = 2;
    u.strStatusBar = "Alert 2";
    BOOST_CHECK(Submit(Sign(u)) == AlertResult::ACCEPTED);           // id 2
    u.nID = 3;
    u.strStatusBar = "Alert 3";
    BOOST_CHECK(Submit(Sign(u)) == AlertResult::ACCEPTED);           // id 3
    BOOST_CHECK_EQUAL(GetAlerts().size(), 3U);

    // nCancel cancels everything up to it.
    u.nID = 4;
    u.nCancel = 2;
    u.nPriority = 100;
    u.strStatusBar = "Alert 4, cancels 1-2";
    BOOST_CHECK(Submit(Sign(u)) == AlertResult::ACCEPTED);
    std::vector<CAlert> held = GetAlerts();
    BOOST_CHECK_EQUAL(held.size(), 2U);
    BOOST_CHECK_EQUAL(held[0].nID, 4);
    BOOST_CHECK_EQUAL(held[1].nID, 3);

    // A cancelled alert that arrives late is refused.
    u = BaseAlert();
    u.nID = 2;
    u.strStatusBar = "Alert 2, late copy";
    BOOST_CHECK(Submit(Sign(u)) == AlertResult::CANCELLED);

    // setCancel cancels by id.
    u = BaseAlert();
    u.nID = 5;
    u.setCancel = {3};
    u.strStatusBar = "Alert 5, cancels 3";
    BOOST_CHECK(Submit(Sign(u)) == AlertResult::ACCEPTED);
    held = GetAlerts();
    BOOST_CHECK_EQUAL(held.size(), 2U);
    BOOST_CHECK_EQUAL(held[0].nID, 4);
    BOOST_CHECK_EQUAL(held[1].nID, 5);

    // Expiry.
    SetMockTime(NOW + 24 * 60 * 60);
    ExpireAlerts();
    BOOST_CHECK(GetAlerts().empty());
}

BOOST_AUTO_TEST_CASE(alert_warnings)
{
    const std::string before = GetWarnings(false).original;
    CUnsignedAlert u = BaseAlert();
    u.nPriority = 5000;
    u.strStatusBar = "Upgrade to <b>EndTimes</b> now";
    BOOST_CHECK(Submit(Sign(u)) == AlertResult::ACCEPTED);
    u.nID = 2;
    u.nPriority = 10;
    u.strStatusBar = "Low priority";
    BOOST_CHECK(Submit(Sign(u)) == AlertResult::ACCEPTED);
    u.nID = 3;
    u.nPriority = 9000;
    u.setSubVer = {"/SomeoneElse:1.0/"};
    u.strStatusBar = "Not for us";
    BOOST_CHECK(Submit(Sign(u)) == AlertResult::ACCEPTED);

    // Highest-priority alert that applies to us; markup removed.
    BOOST_CHECK_EQUAL(GetWarnings(false).original, "Upgrade to bEndTimes/b now");
    const std::string verbose = GetWarnings(true).original;
    BOOST_CHECK(verbose.find("Low priority") != std::string::npos);
    BOOST_CHECK(verbose.find("Not for us") == std::string::npos);

    SetMockTime(NOW + 24 * 60 * 60);
    BOOST_CHECK_EQUAL(GetWarnings(false).original, before);
}

BOOST_AUTO_TEST_CASE(alert_notify)
{
    const fs::path temp = GetDataDir(false) / "alertnotify.txt";
    gArgs.ForceSetArg("-alertnotify", std::string("echo %s >> \"") + temp.string() + "\"");

    CUnsignedAlert u = BaseAlert();
    BOOST_CHECK(Submit(Sign(u)) == AlertResult::ACCEPTED);
    u.nID = 2;
    u.strStatusBar = "Evil Alert'; /bin/ls; echo '";
    BOOST_CHECK(Submit(Sign(u)) == AlertResult::ACCEPTED);
    u.nID = 3;
    u.setSubVer = {"/SomeoneElse:1.0/"};
    u.strStatusBar = "Not for us";
    BOOST_CHECK(Submit(Sign(u)) == AlertResult::ACCEPTED);
    // Duplicates do not notify again.
    u.nID = 1;
    u.setSubVer.clear();
    u.strStatusBar = "Alert 1";
    BOOST_CHECK(Submit(Sign(u)) == AlertResult::DUPLICATE);

#if HAVE_SYSTEM
    std::vector<std::string> lines;
    std::ifstream f(temp.string());
    std::string line;
    while (std::getline(f, line)) lines.push_back(line);
    BOOST_REQUIRE_EQUAL(lines.size(), 2U);
    BOOST_CHECK_EQUAL(lines[0], "Alert 1");
    // The shell metacharacters were stripped: no command ran.
    BOOST_CHECK_EQUAL(lines[1], "Evil Alert; /bin/ls; echo ");
#endif
}

BOOST_AUTO_TEST_SUITE_END()
