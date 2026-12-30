#include "sip/device_manager.h"
#include "sip/sip_auth.h"

#include <iostream>
#include <memory>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

#define EXPECT_TRUE(cond)                                                                   \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << ": " #cond << "\n";    \
            ++g_failures;                                                                   \
        }                                                                                   \
    } while (0)

#define EXPECT_EQ(actual, expected)                                                         \
    do {                                                                                    \
        auto _a = (actual);                                                                 \
        auto _e = (expected);                                                               \
        if (!(_a == _e)) {                                                                  \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << ": " #actual           \
                      << " != " #expected << " (got='" << _a << "', expected='" << _e       \
                      << "')\n";                                                            \
            ++g_failures;                                                                   \
        }                                                                                   \
    } while (0)

const std::string kDev1 = "34020000001320000001";
const std::string kDev2 = "34020000001320000002";
const std::string kRealm = "3402000000";
const std::string kUri = "sip:34020000002000000001@3402000000";

std::string MakeAuthHeader(const std::string& user,
                           const std::string& password,
                           const std::string& nonce,
                           bool use_qop_auth = false) {
    if (!use_qop_auth) {
        const std::string resp = gb28181::ComputeDigestResponse(
            user, kRealm, password, "REGISTER", kUri, nonce);
        return "Digest username=\"" + user + "\", realm=\"" + kRealm +
               "\", nonce=\"" + nonce + "\", uri=\"" + kUri +
               "\", response=\"" + resp + "\", algorithm=MD5";
    }
    const std::string nc = "00000001";
    const std::string cnonce = "0a4f113b";
    const std::string resp = gb28181::ComputeDigestResponse(
        user, kRealm, password, "REGISTER", kUri, nonce, "auth", nc, cnonce);
    return "Digest username=\"" + user + "\", realm=\"" + kRealm +
           "\", nonce=\"" + nonce + "\", uri=\"" + kUri +
           "\", qop=auth, nc=" + nc + ", cnonce=\"" + cnonce +
           "\", response=\"" + resp + "\", algorithm=MD5";
}

// A2: 401 -> Digest MD5 (no-qop & qop=auth & non-DeviceID username) -> 200 OK; wrong password -> 401
void TestAuthFlowAndSkipAuthA2() {
    gb28181::DeviceManagerConfig cfg;
    cfg.realm = kRealm;
    cfg.password = "12345678";
    cfg.keepalive_timeout_ms = 5000;
    cfg.nonce_ttl_ms = 10000;

    gb28181::DeviceManager mgr(cfg);

    // 1. Initial REGISTER without Authorization -> 401 + 32-hex nonce
    auto r1 = mgr.HandleRegister(kDev1, "10.0.0.10", 5060, std::nullopt, 3600, 1000);
    EXPECT_EQ(r1.status_code, 401);
    EXPECT_EQ(r1.challenge_nonce.size(), static_cast<size_t>(32));
    EXPECT_EQ(mgr.OnlineCount(), static_cast<size_t>(0));

    // 2. Wrong password (1 char off) -> 401 + new nonce, not registered
    auto r_bad = mgr.HandleRegister(
        kDev1, "10.0.0.10", 5060, MakeAuthHeader(kDev1, "12345679", r1.challenge_nonce), 3600, 1100);
    EXPECT_EQ(r_bad.status_code, 401);
    EXPECT_EQ(r_bad.challenge_nonce.size(), static_cast<size_t>(32));
    EXPECT_TRUE(r_bad.challenge_nonce != r1.challenge_nonce);
    EXPECT_EQ(mgr.OnlineCount(), static_cast<size_t>(0));

    // 3. Valid password with qop=auth and username != DeviceID -> 200 OK
    auto r_ok = mgr.HandleRegister(
        kDev1, "10.0.0.10", 5060,
        MakeAuthHeader("camera_user", "12345678", r_bad.challenge_nonce, true), 1800, 1200);
    EXPECT_EQ(r_ok.status_code, 200);
    EXPECT_EQ(r_ok.granted_expires, static_cast<uint32_t>(1800));
    EXPECT_EQ(mgr.OnlineCount(), static_cast<size_t>(1));

    // 4. password == "" skips auth without Authorization header
    gb28181::DeviceManagerConfig open_cfg;
    open_cfg.realm = kRealm;
    open_cfg.password = "";
    gb28181::DeviceManager open_mgr(open_cfg);
    auto r_open = open_mgr.HandleRegister(kDev1, "10.0.0.20", 5060, std::nullopt, 600, 2000);
    EXPECT_EQ(r_open.status_code, 200);
    EXPECT_EQ(r_open.granted_expires, static_cast<uint32_t>(600));
    EXPECT_EQ(open_mgr.OnlineCount(), static_cast<size_t>(1));
}

// Edge Case 1 + Single-use nonce replay prevention
void TestNonceExpiredForgedAndReplay() {
    gb28181::DeviceManagerConfig cfg;
    cfg.realm = kRealm;
    cfg.password = "secret99";
    cfg.nonce_ttl_ms = 5000;

    gb28181::DeviceManager mgr(cfg);

    // 1. Forged nonce (never issued by server) -> 401 + not registered
    const std::string forged = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    auto r_forged = mgr.HandleRegister(
        kDev1, "10.0.0.1", 5060, MakeAuthHeader(kDev1, "secret99", forged), 3600, 1000);
    EXPECT_EQ(r_forged.status_code, 401);
    EXPECT_EQ(r_forged.challenge_nonce.size(), static_cast<size_t>(32));
    EXPECT_TRUE(r_forged.challenge_nonce != forged);
    EXPECT_EQ(mgr.OnlineCount(), static_cast<size_t>(0));

    // 2. Expired nonce (t = 1000 + 5000 = 6000) -> 401 + fresh nonce + not registered
    auto r_exp = mgr.HandleRegister(
        kDev1, "10.0.0.1", 5060, MakeAuthHeader(kDev1, "secret99", r_forged.challenge_nonce), 3600, 6000);
    EXPECT_EQ(r_exp.status_code, 401);
    EXPECT_TRUE(r_exp.challenge_nonce != r_forged.challenge_nonce);
    EXPECT_EQ(mgr.OnlineCount(), static_cast<size_t>(0));

    // 3. Fresh nonce succeeds once
    const std::string valid_auth = MakeAuthHeader(kDev1, "secret99", r_exp.challenge_nonce);
    auto r_ok = mgr.HandleRegister(kDev1, "10.0.0.1", 5060, valid_auth, 3600, 6500);
    EXPECT_EQ(r_ok.status_code, 200);
    EXPECT_EQ(mgr.OnlineCount(), static_cast<size_t>(1));

    // 4. Replaying the exact same already-used nonce MUST fail with 401 + new nonce
    auto r_replay = mgr.HandleRegister(kDev1, "10.0.0.99", 9999, valid_auth, 3600, 6600);
    EXPECT_EQ(r_replay.status_code, 401);
    EXPECT_TRUE(r_replay.challenge_nonce != r_exp.challenge_nonce);
    auto dev = mgr.FindDevice(kDev1);
    EXPECT_TRUE(dev.has_value());
    if (dev) {
        // Original session must NOT have been hijacked by replay
        EXPECT_EQ(dev->peer_ip, std::string("10.0.0.1"));
        EXPECT_EQ(dev->peer_port, static_cast<uint16_t>(5060));
    }

    // 5. Retransmitted/spoofed unauthenticated REGISTER must NOT clobber an in-flight valid nonce
    auto c_legit = mgr.HandleRegister(kDev2, "10.0.0.2", 5060, std::nullopt, 3600, 7000, kUri);
    EXPECT_EQ(c_legit.status_code, 401);
    auto c_spoof = mgr.HandleRegister(kDev2, "10.0.0.200", 9999, std::nullopt, 3600, 7100, kUri);
    EXPECT_EQ(c_spoof.status_code, 401);
    // Mismatched request_uri must fail
    auto r_bad_uri = mgr.HandleRegister(
        kDev2, "10.0.0.2", 5060, MakeAuthHeader(kDev2, "secret99", c_spoof.challenge_nonce),
        3600, 7150, "sip:other@3402000000");
    EXPECT_EQ(r_bad_uri.status_code, 401);
    // Legitimate reply using the first in-flight nonce c_legit still succeeds!
    auto r_legit = mgr.HandleRegister(
        kDev2, "10.0.0.2", 5060, MakeAuthHeader(kDev2, "secret99", c_legit.challenge_nonce),
        3600, 7200, kUri);
    EXPECT_EQ(r_legit.status_code, 200);

    // 6. Pending nonce table cap + O(1) FIFO eviction under spoofed flood
    gb28181::DeviceManagerConfig cap_cfg;
    cap_cfg.realm = kRealm;
    cap_cfg.password = "pw";
    cap_cfg.nonce_ttl_ms = 60000;
    cap_cfg.max_pending_nonces = 4;
    gb28181::DeviceManager cap_mgr(cap_cfg);
    std::string first_nonce;
    std::string last_nonce;
    for (int i = 0; i < 20; ++i) {
        auto r = cap_mgr.HandleRegister(kDev1, "10.0.0.1", 5060, std::nullopt, 3600, 1000 + i * 10);
        EXPECT_EQ(r.status_code, 401);
        if (i == 0) first_nonce = r.challenge_nonce;
        last_nonce = r.challenge_nonce;
        EXPECT_TRUE(cap_mgr.PendingNonceCount() <= 4);
    }
    // Oldest nonce was evicted -> 401; newest nonce still valid -> 200
    EXPECT_EQ(cap_mgr.HandleRegister(
        kDev1, "10.0.0.1", 5060, MakeAuthHeader(kDev1, "pw", first_nonce), 3600, 1300).status_code, 401);
    EXPECT_EQ(cap_mgr.HandleRegister(
        kDev1, "10.0.0.1", 5060, MakeAuthHeader(kDev1, "pw", last_nonce), 3600, 1310).status_code, 200);
}

// Edge Case 2: Duplicate DeviceID re-REGISTER supersedes old session; old peer Keepalive cannot renew lease
void TestDuplicateRegisterSupersedesOldSession() {
    gb28181::DeviceManagerConfig cfg;
    cfg.realm = kRealm;
    cfg.password = "";
    cfg.keepalive_timeout_ms = 5000;

    std::vector<std::string> offlines;
    gb28181::DeviceManager mgr(cfg, [&](const std::string& id) { offlines.push_back(id); });

    // First registration from old address
    EXPECT_EQ(mgr.HandleRegister(kDev1, "10.0.0.1", 5060, std::nullopt, 3600, 1000).status_code, 200);

    // Second registration from new address supersedes old session
    EXPECT_EQ(mgr.HandleRegister(kDev1, "10.0.0.2", 6060, std::nullopt, 3600, 2000).status_code, 200);
    auto dev = mgr.FindDevice(kDev1);
    EXPECT_TRUE(dev.has_value());
    if (dev) {
        EXPECT_EQ(dev->peer_ip, std::string("10.0.0.2"));
        EXPECT_EQ(dev->peer_port, static_cast<uint16_t>(6060));
        EXPECT_EQ(dev->last_seen_ms, static_cast<uint64_t>(2000));
    }

    // Old peer Keepalive at t=5000 MUST be rejected and MUST NOT renew last_seen_ms
    EXPECT_TRUE(!mgr.HandleKeepalive(kDev1, "10.0.0.1", 5060, 5000));
    dev = mgr.FindDevice(kDev1);
    EXPECT_TRUE(dev.has_value());
    if (dev) {
        EXPECT_EQ(dev->last_seen_ms, static_cast<uint64_t>(2000));
    }

    // At t=7000 (2000 + 5000), since new peer never sent Keepalive, device times out offline
    mgr.CheckTimeouts(7000);
    EXPECT_EQ(mgr.OnlineCount(), static_cast<size_t>(0));
    EXPECT_EQ(offlines.size(), static_cast<size_t>(1));
    if (!offlines.empty()) {
        EXPECT_EQ(offlines[0], kDev1);
    }

    // Re-register and verify current peer Keepalive DOES renew lease
    EXPECT_EQ(mgr.HandleRegister(kDev1, "10.0.0.2", 6060, std::nullopt, 3600, 8000).status_code, 200);
    EXPECT_TRUE(mgr.HandleKeepalive(kDev1, "10.0.0.2", 6060, 11000));
    mgr.CheckTimeouts(13000); // 13000 - 11000 = 2000 < 5000 -> still online
    EXPECT_EQ(mgr.OnlineCount(), static_cast<size_t>(1));
    mgr.CheckTimeouts(16000); // 16000 - 11000 = 5000 -> offline
    EXPECT_EQ(mgr.OnlineCount(), static_cast<size_t>(0));
    EXPECT_EQ(offlines.size(), static_cast<size_t>(2));
}

// Edge Case 3: REGISTER with Expires=0 deregisters immediately and fires offline callback
void TestExpiresZeroDeregister() {
    gb28181::DeviceManagerConfig cfg;
    cfg.realm = kRealm;
    cfg.password = "pw1234";

    std::vector<std::string> offlines;
    gb28181::DeviceManager mgr(cfg, [&](const std::string& id) { offlines.push_back(id); });

    // Authenticate and register
    auto c1 = mgr.HandleRegister(kDev1, "10.0.0.1", 5060, std::nullopt, 3600, 1000);
    auto r1 = mgr.HandleRegister(
        kDev1, "10.0.0.1", 5060, MakeAuthHeader(kDev1, "pw1234", c1.challenge_nonce), 3600, 1100);
    EXPECT_EQ(r1.status_code, 200);
    EXPECT_EQ(mgr.OnlineCount(), static_cast<size_t>(1));

    // Unauthenticated Expires=0 must challenge 401 and NOT drop the online device
    auto c_unreg = mgr.HandleRegister(kDev1, "10.0.0.1", 5060, std::nullopt, 0, 1200);
    EXPECT_EQ(c_unreg.status_code, 401);
    EXPECT_EQ(mgr.OnlineCount(), static_cast<size_t>(1));
    EXPECT_EQ(offlines.size(), static_cast<size_t>(0));

    // Authenticated Expires=0 immediately removes device and triggers OnDeviceOffline
    auto r_unreg = mgr.HandleRegister(
        kDev1, "10.0.0.1", 5060, MakeAuthHeader(kDev1, "pw1234", c_unreg.challenge_nonce), 0, 1300);
    EXPECT_EQ(r_unreg.status_code, 200);
    EXPECT_EQ(r_unreg.granted_expires, static_cast<uint32_t>(0));
    EXPECT_TRUE(r_unreg.unregistered);
    EXPECT_EQ(mgr.OnlineCount(), static_cast<size_t>(0));
    EXPECT_EQ(offlines.size(), static_cast<size_t>(1));
    if (!offlines.empty()) {
        EXPECT_EQ(offlines[0], kDev1);
    }

    // Deregistering again when already offline returns 200 without duplicate offline callback
    auto c_again = mgr.HandleRegister(kDev1, "10.0.0.1", 5060, std::nullopt, 0, 1400);
    auto r_again = mgr.HandleRegister(
        kDev1, "10.0.0.1", 5060, MakeAuthHeader(kDev1, "pw1234", c_again.challenge_nonce), 0, 1500);
    EXPECT_EQ(r_again.status_code, 200);
    EXPECT_TRUE(!r_again.unregistered);
    EXPECT_EQ(offlines.size(), static_cast<size_t>(1));
}

// Addition 4 & 5: Expires cap at 3600, earlier of keepalive vs register expiry, invalid DeviceID -> 400
void TestExpiresCapDualTimeoutAndInvalidDeviceId() {
    gb28181::DeviceManagerConfig cfg;
    cfg.realm = kRealm;
    cfg.password = "";
    cfg.keepalive_timeout_ms = 90000; // 90s keepalive

    std::vector<std::string> offlines;
    gb28181::DeviceManager mgr(cfg, [&](const std::string& id) { offlines.push_back(id); });

    // Invalid DeviceIDs -> 400 Bad Request
    EXPECT_EQ(mgr.HandleRegister("12345", "10.0.0.1", 5060, std::nullopt, 3600, 1000).status_code, 400);
    EXPECT_EQ(mgr.HandleRegister("3402000000132000000A", "10.0.0.1", 5060, std::nullopt, 3600, 1000).status_code, 400);
    EXPECT_EQ(mgr.HandleRegister("", "10.0.0.1", 5060, std::nullopt, 3600, 1000).status_code, 400);
    EXPECT_EQ(mgr.OnlineCount(), static_cast<size_t>(0));
    EXPECT_EQ(mgr.PendingNonceCount(), static_cast<size_t>(0));

    // Expires > 3600 clamped to 3600
    auto r_cap = mgr.HandleRegister(kDev1, "10.0.0.1", 5060, std::nullopt, 86400, 1000);
    EXPECT_EQ(r_cap.status_code, 200);
    EXPECT_EQ(r_cap.granted_expires, static_cast<uint32_t>(3600));

    // Registration expiry (10s) earlier than keepalive timeout (90s):
    // even with Keepalives at 5s and 9s, device MUST go offline at t=11000!
    auto r_short = mgr.HandleRegister(kDev2, "10.0.0.2", 5060, std::nullopt, 10, 1000);
    EXPECT_EQ(r_short.status_code, 200);
    EXPECT_EQ(r_short.granted_expires, static_cast<uint32_t>(10));
    EXPECT_TRUE(mgr.HandleKeepalive(kDev2, "10.0.0.2", 5060, 6000));
    EXPECT_TRUE(mgr.HandleKeepalive(kDev2, "10.0.0.2", 5060, 10000));
    mgr.CheckTimeouts(10999);
    EXPECT_TRUE(mgr.FindDevice(kDev2).has_value());
    mgr.CheckTimeouts(11000);
    EXPECT_TRUE(!mgr.FindDevice(kDev2).has_value());
    EXPECT_EQ(offlines.size(), static_cast<size_t>(1));
    if (!offlines.empty()) {
        EXPECT_EQ(offlines[0], kDev2);
    }
    // Keepalive after registration expiry cannot revive it
    EXPECT_TRUE(!mgr.HandleKeepalive(kDev2, "10.0.0.2", 5060, 11001));
}

// ASan safety: destroying DeviceManager inside OnDeviceOffline callback
void TestSelfDestructionInCallback() {
    gb28181::DeviceManagerConfig cfg;
    cfg.password = "";
    cfg.keepalive_timeout_ms = 1000;

    std::unique_ptr<gb28181::DeviceManager> mgr;
    int callback_count = 0;
    mgr = std::make_unique<gb28181::DeviceManager>(cfg, [&](const std::string&) {
        ++callback_count;
        mgr.reset();
    });
    mgr->HandleRegister(kDev1, "10.0.0.1", 5060, std::nullopt, 3600, 100);
    mgr->HandleRegister(kDev2, "10.0.0.2", 5060, std::nullopt, 3600, 100);
    mgr->CheckTimeouts(2000);
    EXPECT_EQ(callback_count, 1);

    // Also verify self-destruction triggered by Expires=0 deregistration
    int dereg_cb = 0;
    std::unique_ptr<gb28181::DeviceManager> mgr2;
    mgr2 = std::make_unique<gb28181::DeviceManager>(cfg, [&](const std::string&) {
        ++dereg_cb;
        mgr2.reset();
    });
    mgr2->HandleRegister(kDev1, "10.0.0.1", 5060, std::nullopt, 3600, 100);
    auto r0 = mgr2->HandleRegister(kDev1, "10.0.0.1", 5060, std::nullopt, 0, 200);
    EXPECT_EQ(r0.status_code, 200);
    EXPECT_TRUE(r0.unregistered);
    EXPECT_EQ(dereg_cb, 1);
    EXPECT_TRUE(mgr2 == nullptr);
}

} // namespace

int main() {
    TestAuthFlowAndSkipAuthA2();
    TestNonceExpiredForgedAndReplay();
    TestDuplicateRegisterSupersedesOldSession();
    TestExpiresZeroDeregister();
    TestExpiresCapDualTimeoutAndInvalidDeviceId();
    TestSelfDestructionInCallback();

    if (g_failures == 0) {
        std::cout << "[PASS] test_device_manager\n";
        return 0;
    }
    std::cerr << "[FAIL] test_device_manager: " << g_failures << " failures\n";
    return 1;
}
