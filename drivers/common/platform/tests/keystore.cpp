// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <initializer_list>
#include <map>
#include <thread>
#include <vector>
#include "../KeyStoreStandIn.cpp"
#include "ShadowHashSamples.h"

namespace {
constexpr const char *kExpectedBlob =
    "deae15d1873f2b1701e41805bedb2770e9dabc838fde699ff49c8b5f74731fc54a32da1825f165deb081fc2b4ecaf1a0";
constexpr const char *kExpectedUuid = "1ed1f7c957a7fdc4b189dcc76e3b706f";

std::string hex(const uint8_t *p, size_t n)
{
    static const char kDigits[] = "0123456789abcdef";
    std::string out;
    for (size_t i = 0; i < n; ++i) {
        out += kDigits[p[i] >> 4];
        out += kDigits[p[i] & 15];
    }
    return out;
}

bool decodeDerDict(const uint8_t *p, size_t n, std::map<std::string, int64_t> &ints,
                   std::map<std::string, std::vector<uint8_t>> *octs = nullptr)
{
    size_t at = 0, total = 0;
    uint8_t tag = 0;
    if (!derHeader(p, n, at, tag, total) || tag != 0x31 || at + total != n)
        return false;
    while (at < n) {
        size_t sl = 0, kl = 0, vl = 0;
        uint8_t vtag = 0;
        if (!derHeader(p, n, at, tag, sl) || tag != 0x30)
            return false;
        const size_t end = at + sl;
        if (!derHeader(p, end, at, tag, kl) || tag != 0x0c)
            return false;
        std::string key(reinterpret_cast<const char *>(p + at), kl);
        at += kl;
        if (!derHeader(p, end, at, vtag, vl) || at + vl != end)
            return false;
        if (vtag == 0x02) {
            if (!vl || vl > 8)
                return false;
            uint64_t v = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int8_t>(p[at])));
            for (size_t k = 1; k < vl; ++k)
                v = (v << 8) | p[at + k];
            ints[key] = static_cast<int64_t>(v);
        } else if (vtag == 0x04 && octs) {
            (*octs)[key].assign(p + at, p + at + vl);
        } else {
            return false;
        }
        at = end;
    }
    return true;
}

bool decodeDerState(const uint8_t *p, size_t n, std::map<std::string, int64_t> &out)
{
    return decodeDerDict(p, n, out);
}

IOUserClient *openAs(AppleKeyStore *service, MockTask &task, uid_t uid)
{
    gCurrentUid = uid;
    IOUserClient *client = nullptr;
    IOReturn rc = service->newUserClient(&task, &task, 0, nullptr, &client);
    assert(rc == kIOReturnSuccess && client);
    return client;
}

void destroyService(AppleKeyStore *service)
{
    service->stop(nullptr);
    service->free();
    service->release();
}

// The DER aks_set_configuration sends: SET { SEQUENCE { UTF8String key, value } ... }.
struct ConfigItem {
    std::string key;
    uint8_t tag;
    std::vector<uint8_t> value;
};

void derTlv(std::vector<uint8_t> &out, uint8_t tag, const std::vector<uint8_t> &content)
{
    out.push_back(tag);
    if (content.size() >= 0x100) {
        out.push_back(0x82);
        out.push_back(static_cast<uint8_t>(content.size() >> 8));
    } else if (content.size() >= 0x80) {
        out.push_back(0x81);
    }
    out.push_back(static_cast<uint8_t>(content.size()));
    out.insert(out.end(), content.begin(), content.end());
}

std::vector<uint8_t> configDer(const std::vector<ConfigItem> &items)
{
    std::vector<uint8_t> body;
    for (const ConfigItem &item : items) {
        std::vector<uint8_t> seq;
        derTlv(seq, 0x0c, std::vector<uint8_t>(item.key.begin(), item.key.end()));
        derTlv(seq, item.tag, item.value);
        derTlv(body, 0x30, seq);
    }
    std::vector<uint8_t> der;
    derTlv(der, 0x31, body);
    return der;
}

const ConfigItem kGpOff{"gp", 0x02, {0x7f, 0xff, 0xff, 0xff}};
const ConfigItem kPasscode{"p", 0x04, {'s', 'e', 'c', 'r', 'e', 't'}};

IOReturn setConfig(IOUserClient *client, int64_t bag, const std::vector<uint8_t> &der)
{
    uint64_t in[3] = {static_cast<uint64_t>(bag), reinterpret_cast<uintptr_t>(der.data()), der.size()};
    IOExternalMethodArguments args{in, 3};
    return client->externalMethod(30, &args);
}

// Returns the grace period and the configuration flags, or -1 for one the dictionary lacks.
IOReturn getGracePeriod(IOUserClient *client, int64_t bag, int64_t &gp, int64_t *flags = nullptr)
{
    uint64_t in = static_cast<uint64_t>(bag);
    uint8_t buf[64]{};
    IOExternalMethodArguments args{&in, 1, nullptr, 0, buf, sizeof(buf)};
    IOReturn rc = client->externalMethod(31, &args);
    std::map<std::string, int64_t> decoded;
    gp = -1;
    if (flags)
        *flags = -1;
    if (rc == kIOReturnSuccess && decodeDerState(buf, args.structureOutputSize, decoded)) {
        if (decoded.count("gp"))
            gp = decoded["gp"];
        if (flags && decoded.count("cf"))
            *flags = decoded["cf"];
    }
    return rc;
}

std::string nvramGracePeriod()
{
    const std::vector<uint8_t> &v = gNvram["sm8750-keystore-grace-period"];
    return std::string(v.begin(), v.end());
}

// MKBLockDevice (8) and MKBLockDeviceNow (32): scalar bag.
IOReturn lockDevice(IOUserClient *client, int64_t bag, bool now)
{
    uint64_t in = static_cast<uint64_t>(bag);
    IOExternalMethodArguments args{&in, 1};
    return client->externalMethod(now ? 32 : 8, &args);
}

// MKBUnlockDevice (9): scalars bag, password address and length, and whether the secret is an ACM context.
IOReturn unlockDevice(IOUserClient *client, int64_t bag, const char *password, uint64_t acm = 0)
{
    uint64_t in[4] = {static_cast<uint64_t>(bag), reinterpret_cast<uintptr_t>(password),
                      password ? std::strlen(password) : 0, acm};
    IOExternalMethodArguments args{in, 4};
    return client->externalMethod(9, &args);
}

// aks_change_secret (15): bag, generation, flags byte, old and new password, KEK, further secret, option flags.
IOReturn changeSecret(IOUserClient *client, int64_t bag, const char *oldPassword, const char *newPassword,
                      uint32_t count = 12)
{
    uint64_t in[12] = {static_cast<uint64_t>(bag), 0, 0xff, reinterpret_cast<uintptr_t>(oldPassword),
                       std::strlen(oldPassword), reinterpret_cast<uintptr_t>(newPassword), std::strlen(newPassword),
                       0, 0, 0, 0, 0};
    uint64_t out = 7;
    IOExternalMethodArguments args{in, count, &out, 1};
    const IOReturn rc = client->externalMethod(15, &args);
    assert(rc != kIOReturnSuccess || out == 0);
    return rc;
}

using Messages = std::vector<std::pair<UInt32, int32_t>>;
const std::pair<UInt32, int32_t> kChanged{kLockStateChangedMessage, -3}, kFirstUnlock{kFirstUnlockMessage, -3};

Messages takeMessages(IOService *service)
{
    Messages taken;
    taken.swap(service->messages);
    return taken;
}

// make-shadowhash-samples.py's output.
const std::map<std::string, std::string> kSamplePins = {
    {"Seed", "5dbb9e8e151c9426c5df5168ae527867275ccec635bc4f8f909fa050bd603399"},
    {"User", "78a34c1a527d8424dea93aae9972040b3fc8a66861a1a1a04da82644268523ab"},
    {"Reset", "69696c725d41576666f0a433a554ef166602d70151f2d2cfe4209b086d27b273"},
    {"Other", "7d0258007b1de22e1792e209c5c293c3ebda5693078a9b2322228ddd2b0fdd75"},
    {"Root", "8c425043cc4200a60cc525c5d2908a699a9cd312600f1e1c4c5ed938527233fc"},
    {"NoShadow", "047bca812ce46c362ef53af9ec5f0d7cc8f75c05f060e35322b1e2f3501e0465"},
    {"Truncated", "e49ea3a6aab51ddbcf20f000dca2cd10de98853023620c7946407eef238ab576"},
    {"Magic", "5eb5c0d154f2ff98e8fa3814f5e65dbc36b2c943dcea64105b771e9f1501842e"},
    {"OffsetWidth", "69238b612e0a54ef23c41a60ace7baa9b653a95e9391eb3eac78166bc9f00839"},
    {"RefWidth", "1571c933b9b1e46681cfba6bb48b1364165b429602fb7b4c34379a1bc015fdd4"},
    {"Top", "ed01af19d28e63df9bbd11017802e77f2bffb8ee619738bb3841c935c9156b13"},
    {"Count", "721a5d65d1e13b94e415d160edcdf4fb8c1e93ed28912e7b592ff7a01f61f574"},
    {"Table", "c8c8c9ee59f278bf23afafce34840f37220ad8eace2e804ef146671a61e7f6e1"},
    {"ObjectPastTable", "48a6b00469e8b83c5e83f3f9afc1e1523872f01ebefa00572bf6cd736e9a2a23"},
    {"DataLength", "1d71353e0031196e95d9baa3b06633ceb77bcc8d5c16ed1c2e069756aa63d98e"},
    {"ShadowNotArray", "1c00c03399d06172560fe2c55ec781c3e68ab5ce17cafd7cb9f8c32bf512ef68"},
    {"ShadowTwo", "fe1a88b7e09ee398ac8fccffb87156c8da15dc0b096f57d16e865b41abf14ad5"},
    {"ShadowString", "802a4f3be11819b1dbe2179885d64c20b56547cc568b6f49dd36e003b292ec53"},
    {"InnerTruncated", "b45d56e3226b79c809b0b587fd9bfa499b1d99bf0b5ef7a2a537f25958abf2f3"},
    {"InnerTooLarge", "2500d65dfb5be29abf447e91be4bacc336dd0994970b95bbd7890c8e52edb1f2"},
    {"EntryArray", "377410e394354c1c9d38eaf8f5b03f9cda168dab7a1bf760027250a8bf92dcd0"},
    {"NoEntry", "20522b92ce382a55f5bebca95330fbfcabfe55a2f36c5b23472fc0eb119f1971"},
    {"Entropy127", "143a4e00e3f32347ae58a5cc4d3a35f3456d813e2b3fba951e5db7c762d959a2"},
    {"Entropy129", "5024a5cc54b224a6c74a107e55a40c693a0e9410fcf9b5d54e7b781d3769e82d"},
    {"Salt31", "df3c4ac56347372e9fd47f2f9f7f82ac8a6fab0d1cf2db4a843952b5adef134c"},
    {"Iterations0", "8f7aa876c1005a316a59b8d1f172cb72bfbf8d6a0537157a852c24e39aebfafa"},
    {"IterationsHigh", "71fbec42efaa4f93cb86a9f8ee3683385da94f3b8f3d9ba242423efd92577253"},
    {"IterationsWide", "09ed179661e1e3fe0f8516933025914de1c053a77975ade7d77b80fd896415da"},
    {"IterationsString", "3875c0eb427d67ed008dd547d66e3d516e6a80386a624fd75f5da664816b5097"},
    {"UidArray", "57e7a41a1f16f75f528ad05f7a83a90a295885c6aaa596440120f079f0f400d7"},
};

std::vector<uint8_t> sample(const std::string &name)
{
    for (const shadowhash_samples::Sample &s : shadowhash_samples::kSamples) {
        if (name != s.name)
            continue;
        std::vector<uint8_t> bytes;
        for (const char *h = s.hex; h[0] && h[1]; h += 2)
            bytes.push_back(static_cast<uint8_t>(std::stoi(std::string(h, 2), nullptr, 16)));
        uint8_t digest[32];
        unsigned int len = 0;
        EVP_Digest(bytes.data(), bytes.size(), digest, &len, EVP_sha256(), nullptr);
        assert(hex(digest, sizeof(digest)) == kSamplePins.at(name));
        return bytes;
    }
    assert(false);
    return {};
}

const std::string kUsers = "/private/var/db/dslocal/nodes/Default/users";

// The service account also carries uid 501: underscore names are not user records.
void installUsers(const std::vector<uint8_t> &record)
{
    gFiles.clear();
    gFiles[kUsers] = MockFile{{}, 0, 0755, true};
    gFiles[kUsers + "/root.plist"] = MockFile{sample("Root")};
    gFiles[kUsers + "/_www.plist"] = MockFile{sample("User")};
    gFiles[kUsers + "/other.plist"] = MockFile{sample("Other")};
    gFiles[kUsers + "/erhai.plist"] = MockFile{record};
}

// Lock state from selector 7 and from the DER of 17 and 35, which must agree.
struct LockState {
    uint64_t bits;
    int64_t ss, sls;
    bool operator==(const LockState &o) const { return bits == o.bits && ss == o.ss && sls == o.sls; }
};
constexpr LockState kUnlocked{4, 4, 0}, kNeverUnlocked{1, 0, 1}, kLocked{5, 4, 1}, kLocking{4, 4, 2};

LockState lockState(IOUserClient *client, int64_t bag)
{
    uint64_t raw = static_cast<uint64_t>(bag), bits = 0;
    IOExternalMethodArguments ls{&raw, 1, &bits, 1};
    assert(client->externalMethod(7, &ls) == kIOReturnSuccess);
    LockState state{bits, -1, -1};
    for (uint32_t sel : {17u, 35u}) {
        uint8_t buf[256]{};
        IOExternalMethodArguments ds{&raw, 1, nullptr, 0, buf, sizeof(buf)};
        assert(client->externalMethod(sel, &ds) == kIOReturnSuccess);
        std::map<std::string, int64_t> decoded;
        assert(decodeDerState(buf, ds.structureOutputSize, decoded) && decoded["bh"] == 0);
        assert(state.ss == -1 || (state.ss == decoded["ss"] && state.sls == decoded["sls"]));
        state.ss = decoded["ss"];
        state.sls = decoded["sls"];
    }
    return state;
}
}  // namespace

int main()
{
    auto *service = new AppleKeyStore;
    assert(service->init());

    // Real macOS 27.3 caller profiles (verified from 26C62 OS volume).
    MockTask loginwindow{true, {"com.apple.keystore.config.set", "com.apple.keystore.console",
                                "com.apple.keystore.device", "com.apple.keystore.device.smart-card",
                                "com.apple.keystore.domain.console", "com.apple.keystore.stash.access"}};
    MockTask keybagd{true, {"com.apple.keystore.config.bind_kek_to_kb", "com.apple.keystore.config.set.user_uuid",
                            "com.apple.keystore.device", "com.apple.keystore.device.verify",
                            "com.apple.keystore.escrow.create", "com.apple.keystore.filevault",
                            "com.apple.keystore.stash.access"}};
    MockTask userauthd{false, {"com.apple.keystore.device", "com.apple.keystore.device.verify"}};
    MockTask opendirectoryd{true, {"com.apple.keystore.domain.select", "com.apple.keystore.filevault"}};
    MockTask apfs{true, {"com.apple.keystore.filevault"}};
    MockTask laRemote{false, {"com.apple.keystore.console", "com.apple.keystore.device",
                              "com.apple.keystore.device.verify", "com.apple.keystore.filevault"}};
    MockTask authd{true, {"com.apple.keystore.console", "com.apple.keystore.filevault"}};
    MockTask securityAgent{false, {"com.apple.keystore.console"}};
    MockTask plainNonRoot{false, {}};
    MockTask userBt{false, {"com.apple.BluetoothServices"}};
    MockTask nonRootAksd{false, {"com.apple.keystore.domain.select", "com.apple.keystore.config.set.user_uuid"}};

    MockTask bluetoothd{true, {"com.apple.BluetoothServices"}};
    MockTask systemSecd{true, {"com.apple.keystore.access-keychain-keys", "com.apple.keystore.info"}};
    MockTask coreauthd{true, {"com.apple.keystore.access-keychain-keys", "com.apple.keystore.device",
                              "com.apple.keystore.device.verify", "com.apple.keystore.filevault"}};
    MockTask userSecd{false, {"com.apple.keystore.access-keychain-keys"}};
    MockTask applekeystored{true, {"com.apple.keystore.domain.select", "com.apple.keystore.config.set.user_uuid",
                                   "com.apple.keystore.config.bind_kek_to_kb", "com.apple.keystore.device",
                                   "com.apple.keystore.filevault", "com.apple.keystore.stash.access"}};
    MockTask chronod{false, {"com.apple.chrono.event-service-publisher", "com.apple.private.chrono-extension-host"}};
    MockTask notificationCenter{false, {"com.apple.chrono.event-service-publisher",
                                        "com.apple.private.chrono-extension-host", "com.apple.chrono.widgetRenderer"}};
    MockTask sysadminctl{false, {"com.apple.private.admin.writeconfig"}};
    MockTask lockScreen{false, {"com.apple.private.admin.writeconfig", "com.apple.private.CoreAuthentication.SPI"}};
    MockTask syspolicyd{true, {"com.apple.keystore.filevault", "com.apple.private.CoreAuthentication.SPI"}};

    for (MockTask *caller : {&loginwindow, &keybagd, &opendirectoryd, &laRemote, &authd, &securityAgent,
                             &userauthd, &nonRootAksd}) {
        IOUserClient *viaDict = nullptr, *viaType = nullptr;
        gCurrentUid = caller->admin ? 0 : 501;
        assert(service->newUserClient(caller, caller, 0, nullptr, &viaDict) == kIOReturnSuccess && viaDict);
        assert(service->newUserClient(caller, caller, 0, &viaType) == kIOReturnSuccess && viaType);
        viaDict->release();
        viaType->release();
    }

    gChosenChipId.data = {1, 2, 3, 4, 5, 6, 7, 8};
    gSessionUid = 501;
    installUsers(sample("User"));
    // Opened by path before start().
    IOUserClient *lw = openAs(service, loginwindow, 501);
    IOUserClient *widgets = openAs(service, chronod, 501);
    IOUserClient *btState = openAs(service, bluetoothd, 0);
    assert(lockState(widgets, -3) == kNeverUnlocked && lockState(btState, -6) == kNeverUnlocked);
    assert(lockState(widgets, 0) == kUnlocked && lockState(btState, -3) == kUnlocked);
    assert(takeMessages(service).empty());
    assert(unlockDevice(lw, -3, "secret") == kIOReturnSuccess);
    assert(lockState(widgets, -3) == kUnlocked && lockState(btState, -6) == kUnlocked);
    assert((takeMessages(service) == Messages{kChanged, kFirstUnlock}));
    assert(service->start(nullptr) && service->publications == 1);

    // Every other caller opens, as on macOS. Without a policy row it reads the device keybag's lock state, a
    // -uid state query answers as for bluetoothd, and key wrapping, the keybag lifecycle and the system bag's
    // handle, UUID, generation and cache flow return NotPermitted.
    for (MockTask *caller : {&apfs, &plainNonRoot, &userBt, &chronod, &notificationCenter, &sysadminctl,
                             &lockScreen, &syspolicyd}) {
        IOUserClient *viaDict = nullptr, *viaType = nullptr;
        gCurrentUid = caller->admin ? 0 : 501;
        assert(service->newUserClient(caller, caller, 0, nullptr, &viaDict) == kIOReturnSuccess && viaDict);
        assert(service->newUserClient(caller, caller, 0, &viaType) == kIOReturnSuccess && viaType);
        viaType->release();
        IOUserClient *c = viaDict;
        IOExternalMethodArguments open0{};
        assert(c->externalMethod(0, &open0) == kIOReturnSuccess);
        for (int64_t bag : {int64_t(0), int64_t(-3)}) {
            uint64_t raw = static_cast<uint64_t>(bag), lock = 0;
            IOExternalMethodArguments ls{&raw, 1, &lock, 1};
            assert(c->externalMethod(7, &ls) == kIOReturnSuccess && lock == 4);
            for (uint32_t sel : {17u, 35u}) {
                uint8_t buf[256]{};
                IOExternalMethodArguments ds{&raw, 1, nullptr, 0, buf, sizeof(buf)};
                assert(c->externalMethod(sel, &ds) == kIOReturnSuccess);
                std::map<std::string, int64_t> decoded;
                assert(decodeDerState(buf, ds.structureOutputSize, decoded));
                assert(decoded["sls"] == 0 && decoded["ss"] == 4 && decoded["bh"] == 0);
            }
            // The configuration too.
            int64_t gp = 0;
            int64_t flags = -1;
            assert(getGracePeriod(c, bag, gp, &flags) == kIOReturnSuccess && gp == 0 && flags == 1);
        }
        uint64_t user = static_cast<uint64_t>(static_cast<int64_t>(-501)), lock = 0;
        IOExternalMethodArguments userLock{&user, 1, &lock, 1};
        assert(c->externalMethod(7, &userLock) == kAksError);
        uint8_t buf[256]{};
        for (uint32_t sel : {17u, 35u}) {
            IOExternalMethodArguments ds{&user, 1, nullptr, 0, buf, sizeof(buf)};
            assert(c->externalMethod(sel, &ds) == kIOReturnNotFound);
        }
        int64_t gp = 0;
        assert(getGracePeriod(c, -501, gp) == kIOReturnNotFound);
        uint64_t in[2] = {0, 7}, out = 0;
        uint8_t key[16]{1}, blob[32]{};
        IOExternalMethodArguments w{in, 2, &out, 1, blob, sizeof(blob), nullptr, 0, key, sizeof(key)};
        assert(c->externalMethod(10, &w) == kIOReturnNotPermitted);
        IOExternalMethodArguments u{in, 2, nullptr, 0, key, sizeof(key), nullptr, 0, blob, 24};
        assert(c->externalMethod(11, &u) == kIOReturnNotPermitted);
        for (uint32_t sel : {2u, 3u, 4u, 5u, 6u, 8u, 9u, 12u, 13u, 14u, 32u, 40u, 160u}) {
            IOExternalMethodArguments b{in, 1, &out, 1};
            assert(c->externalMethod(sel, &b) == kIOReturnNotPermitted);
        }
        IOExternalMethodArguments id{in, 1, nullptr, 0, buf, 16};
        assert(c->externalMethod(23, &id) == kIOReturnNotPermitted);
        c->release();
    }
    assert(service->newUserClient(nullptr, &systemSecd, 0, nullptr, nullptr) == kIOReturnNotReady);

    {
        IOUserClient *admin = openAs(service, sysadminctl, 501);
        IOUserClient *pane = openAs(service, lockScreen, 501);
        IOUserClient *reader = openAs(service, chronod, 501);
        int64_t gp = -1;
        assert(setConfig(admin, -3, configDer({kGpOff})) == kIOReturnNotPermitted);
        assert(setConfig(admin, -3, configDer({{"gp", 0x02, {0x3c}}, {"p", 0x04, {}}})) == kIOReturnNotPermitted);
        assert(!gNvram.count("sm8750-keystore-grace-period"));
        int64_t flags = -1;
        assert(setConfig(admin, -3, configDer({kGpOff, kPasscode})) == kIOReturnSuccess);
        assert(getGracePeriod(reader, -3, gp, &flags) == kIOReturnSuccess && gp == 0x7fffffff && flags == 1);
        assert(getGracePeriod(pane, 0, gp) == kIOReturnSuccess && gp == 0x7fffffff);
        assert(setConfig(pane, 0, configDer({{"acmh", 0x04, {1, 2, 3, 4}}, {"gp", 0x02, {0x01, 0x2c}}})) ==
               kIOReturnSuccess);
        assert(getGracePeriod(reader, 0, gp, &flags) == kIOReturnSuccess && gp == 300 && flags == 1);

        ConfigItem wrong{"p", 0x04, {'w', 'r', 'o', 'n', 'g'}};
        gLog.clear();
        assert(setConfig(admin, -3, configDer({{"gp", 0x02, {0x05}}, wrong})) == kIOReturnNotPermitted);
        assert(gLog.size() == 1 && gLog[0].find("wrong") == std::string::npos);
        assert(setConfig(admin, -3, configDer({{"gp", 0x02, {0x05}}, wrong, {"acmh", 0x04, {1}}})) ==
               kIOReturnNotPermitted);
        gSessionUid = 0xffffffff;
        assert(setConfig(admin, -3, configDer({{"gp", 0x02, {0x05}}, kPasscode})) == kIOReturnNotPermitted);
        gSessionUid = 501;
        assert(setConfig(admin, -3, configDer({{"gp", 0x02, {0x05}}, kPasscode, kPasscode})) == kIOReturnBadArgument);
        assert(getGracePeriod(reader, 0, gp) == kIOReturnSuccess && gp == 300);

        gPlatformBinary = false;
        assert(setConfig(pane, 0, configDer({{"acmh", 0x04, {1, 2, 3, 4}}, {"gp", 0x02, {0x05}}})) ==
               kIOReturnNotPermitted);
        assert(setConfig(admin, -3, configDer({{"gp", 0x02, {0x05}}, kPasscode})) == kIOReturnSuccess);
        assert(setConfig(lw, -3, configDer({{"gp", 0x02, {0x06}}})) == kIOReturnSuccess);
        gPlatformBinary = true;
        assert(setConfig(admin, -3, configDer({{"gp", 0x02, {0x01, 0x2c}}, kPasscode})) == kIOReturnSuccess);

        // ACM handles of 200 and 300 bytes take the one- and two-byte DER length forms.
        for (size_t n : {size_t(200), size_t(300)}) {
            ConfigItem longHandle{"acmh", 0x04, std::vector<uint8_t>(n, 'x')};
            assert(setConfig(admin, -3, configDer({{"gp", 0x02, {0x05}}, longHandle})) == kIOReturnSuccess);
        }

        // Other configuration keys need the Secure Enclave; out-of-range periods and bad DER are refused.
        assert(setConfig(admin, -3, configDer({kGpOff, kPasscode, {"bd", 0x02, {0x01}}})) == kIOReturnNotPermitted);
        assert(setConfig(admin, -3, configDer({{"gp", 0x02, {0xff}}, kPasscode})) == kIOReturnBadArgument);
        assert(setConfig(admin, -3, configDer({{"gp", 0x02, {0x00, 0x80, 0x00, 0x00, 0x00}}, kPasscode})) ==
               kIOReturnBadArgument);
        assert(setConfig(admin, -3, configDer({kPasscode})) == kIOReturnBadArgument);
        std::vector<uint8_t> truncated = configDer({kGpOff, kPasscode});
        truncated.pop_back();
        truncated[1] = static_cast<uint8_t>(truncated.size() - 2);
        assert(setConfig(admin, -3, truncated) == kIOReturnBadArgument);
        assert(setConfig(admin, -3, std::vector<uint8_t>(kMaxConfigBytes + 1, 0x31)) == kIOReturnBadArgument);
        uint64_t nullIn[3] = {static_cast<uint64_t>(-3), 0, 8};
        IOExternalMethodArguments nullArgs{nullIn, 3};
        assert(admin->externalMethod(30, &nullArgs) == kIOReturnBadArgument);
        assert(setConfig(admin, -501, configDer({kGpOff, kPasscode})) == kIOReturnNotFound);
        assert(getGracePeriod(reader, -3, gp) == kIOReturnSuccess && gp == 5);

        assert(setConfig(lw, -3, configDer({kGpOff})) == kIOReturnSuccess);
        assert(getGracePeriod(reader, -3, gp) == kIOReturnSuccess && gp == 0x7fffffff);

        assert(setConfig(admin, -3, configDer({{"gp", 0x02, {0x01, 0x2c}}, kPasscode})) == kIOReturnSuccess);
        assert(nvramGracePeriod() == "300");
        for (const char *bad : {"", "12a", "2147483648", "99999999999"}) {
            gNvram["sm8750-keystore-grace-period"].assign(bad, bad + std::strlen(bad));
            assert(getGracePeriod(reader, -3, gp, &flags) == kIOReturnSuccess && gp == 0 && flags == 1);
        }
        admin->release();
        pane->release();
        reader->release();
    }

    {
        IOUserClient *admin = openAs(service, sysadminctl, 501);
        IOUserClient *agent = openAs(service, securityAgent, 501);
        auto setGp = [&](std::vector<uint8_t> value) {
            assert(setConfig(admin, -3, configDer({{"gp", 0x02, value}, kPasscode})) == kIOReturnSuccess);
        };
        for (IOUserClient *c : {widgets, admin, agent}) {
            assert(lockDevice(c, -3, false) == kIOReturnNotPermitted);
            assert(lockDevice(c, -3, true) == kIOReturnNotPermitted);
            assert(unlockDevice(c, -3, "secret") == kIOReturnNotPermitted);
        }

        setGp({0x00});
        assert(lockDevice(lw, -3, false) == kIOReturnSuccess);
        assert(lockState(widgets, -3) == kLocked && lockState(btState, -6) == kLocked && lockState(widgets, -6) == kLocked);
        assert(lockState(widgets, 0) == kUnlocked && lockState(btState, -3) == kUnlocked);
        assert(unlockDevice(lw, -3, nullptr) == kIOReturnNotPermitted);
        assert(unlockDevice(lw, -3, "") == kIOReturnNotPermitted);
        assert(unlockDevice(lw, -3, "wrong") == kIOReturnNotPermitted);
        assert(unlockDevice(lw, -3, "secret", 1) == kIOReturnNotPermitted);
        assert(lockState(widgets, -3) == kLocked);
        assert(unlockDevice(lw, -3, "secret") == kIOReturnSuccess && lockState(widgets, -3) == kUnlocked);

        setGp({0x01, 0x2c});
        assert(lockDevice(lw, -3, false) == kIOReturnSuccess && lockState(widgets, -3) == kLocking);
        gContinuousTime += 299 * NSEC_PER_SEC;
        assert(lockState(widgets, -3) == kLocking);
        assert(unlockDevice(lw, -3, nullptr) == kIOReturnSuccess && lockState(widgets, -3) == kUnlocked);
        gContinuousTime += 1000 * NSEC_PER_SEC;
        assert(lockState(widgets, -3) == kUnlocked);

        assert(lockDevice(lw, -3, false) == kIOReturnSuccess);
        gContinuousTime += 200 * NSEC_PER_SEC;
        assert(lockDevice(lw, -3, false) == kIOReturnSuccess);
        setGp({0x0a});
        gContinuousTime += 99 * NSEC_PER_SEC;
        assert(lockState(widgets, -3) == kLocking);
        gContinuousTime += NSEC_PER_SEC;
        assert(lockState(widgets, -3) == kLocked && unlockDevice(lw, -3, nullptr) == kIOReturnNotPermitted);
        assert(lockDevice(lw, -3, false) == kIOReturnSuccess && lockState(widgets, -3) == kLocked);
        assert(unlockDevice(lw, -501, "secret") == kIOReturnSuccess && lockState(widgets, -3) == kUnlocked);

        assert(lockDevice(lw, -501, true) == kIOReturnSuccess && lockState(widgets, -3) == kLocked);
        assert(unlockDevice(lw, -3, "secret") == kIOReturnSuccess);

        setGp({0x7f, 0xff, 0xff, 0xff});
        assert(lockDevice(lw, -3, false) == kIOReturnSuccess);
        gContinuousTime += 100000 * NSEC_PER_SEC;
        assert(lockState(widgets, -3) == kUnlocked && unlockDevice(lw, -3, nullptr) == kIOReturnSuccess);

        for (int64_t bag : {int64_t(0), int64_t(-2), int64_t(1), int64_t(-499)}) {
            assert(lockDevice(lw, bag, false) == kAksError && unlockDevice(lw, bag, "secret") == kAksError);
        }
        uint64_t shortIn[2] = {static_cast<uint64_t>(-3), 0};
        IOExternalMethodArguments shortArgs{shortIn, 2};
        assert(lw->externalMethod(9, &shortArgs) == kIOReturnBadArgument);
        std::string longPassword(kMaxSecretBytes + 1, 'x');
        assert(unlockDevice(lw, -3, longPassword.c_str()) == kIOReturnBadArgument);
        uint64_t nullIn[3] = {static_cast<uint64_t>(-3), 0, 6};
        IOExternalMethodArguments nullArgs{nullIn, 3};
        assert(lw->externalMethod(9, &nullArgs) == kIOReturnBadArgument);
        assert(lockState(widgets, -3) == kUnlocked);
        setGp({0x01, 0x2c});
        admin->release();
        agent->release();
    }

    {
        takeMessages(service);
        assert(lockDevice(lw, -3, false) == kIOReturnSuccess && (takeMessages(service) == Messages{kChanged}));
        advanceAwake(299 * NSEC_PER_SEC);
        runDueThreadCalls();
        assert(takeMessages(service).empty() && lockState(widgets, -3) == kLocking);
        advanceAwake(NSEC_PER_SEC);
        runDueThreadCalls();
        assert((takeMessages(service) == Messages{kChanged}));
        assert(lockState(widgets, -3) == kLocked && takeMessages(service).empty());
        assert(unlockDevice(lw, -3, nullptr) == kIOReturnNotPermitted && takeMessages(service).empty());
        assert(unlockDevice(lw, -3, "secret") == kIOReturnSuccess && (takeMessages(service) == Messages{kChanged}));

        assert(lockDevice(lw, -3, false) == kIOReturnSuccess && (takeMessages(service) == Messages{kChanged}));
        gContinuousTime += 400 * NSEC_PER_SEC;
        runDueThreadCalls();
        assert(takeMessages(service).empty());
        assert(lockState(widgets, -3) == kLocked && (takeMessages(service) == Messages{kChanged}));
        advanceAwake(300 * NSEC_PER_SEC);
        runDueThreadCalls();
        assert(takeMessages(service).empty());
        assert(unlockDevice(lw, -3, "secret") == kIOReturnSuccess && (takeMessages(service) == Messages{kChanged}));

        assert(lockDevice(lw, -3, false) == kIOReturnSuccess && (takeMessages(service) == Messages{kChanged}));
        assert(unlockDevice(lw, -3, nullptr) == kIOReturnSuccess && (takeMessages(service) == Messages{kChanged}));
        advanceAwake(300 * NSEC_PER_SEC);
        runDueThreadCalls();
        assert(takeMessages(service).empty() && lockState(widgets, -3) == kUnlocked);

        assert(lockDevice(lw, -3, true) == kIOReturnSuccess && (takeMessages(service) == Messages{kChanged}));
        assert(lockDevice(lw, -3, true) == kIOReturnSuccess && takeMessages(service).empty());
        assert(unlockDevice(lw, -3, "secret") == kIOReturnSuccess && (takeMessages(service) == Messages{kChanged}));
    }

    {
        IOUserClient *agent = openAs(service, securityAgent, 501);
        auto relock = [&] { assert(lockDevice(lw, -3, true) == kIOReturnSuccess); };
        // The image's seed account (100000 rounds).
        installUsers(sample("Seed"));
        relock();
        gLog.clear();
        assert(unlockDevice(lw, -3, "wrong") == kIOReturnNotPermitted && lockState(widgets, -3) == kLocked);
        assert(gLog.size() == 1 && gLog[0].find("wrong") == std::string::npos &&
               gLog[0].find("does not match") != std::string::npos);
        assert(unlockDevice(lw, -3, "secret") == kIOReturnSuccess && lockState(widgets, -3) == kUnlocked);

        // An administrator reset rewrites the record.
        installUsers(sample("Reset"));
        relock();
        assert(unlockDevice(lw, -3, "secret") == kIOReturnNotPermitted);
        assert(unlockDevice(lw, -501, "changed") == kIOReturnSuccess && lockState(widgets, -3) == kUnlocked);

        assert(changeSecret(lw, -3, "secret", "changed") == kIOReturnSuccess);
        installUsers(sample("User"));
        assert(changeSecret(lw, -3, "secret", "changed") == kIOReturnSuccess);
        assert(changeSecret(lw, -3, "wrong", "changed") == kIOReturnNotPermitted);
        assert(changeSecret(agent, -3, "secret", "changed") == kIOReturnNotPermitted);
        assert(changeSecret(lw, 0, "secret", "changed") == kAksError);
        assert(changeSecret(lw, -3, "secret", "") == kIOReturnBadArgument);
        assert(changeSecret(lw, -3, "secret", "changed", 10) == kIOReturnBadArgument);
        assert(changeSecret(lw, -3, "changed", "secret", 11) == kIOReturnSuccess);

        relock();
        assert(unlockDevice(lw, -502, "secret") == kIOReturnNotPermitted);
        assert(unlockDevice(lw, -503, "secret") == kIOReturnNotPermitted);
        gSessionUid = 0xffffffff;
        assert(unlockDevice(lw, -3, "secret") == kIOReturnNotPermitted);
        gSessionUid = 501;

        for (const char *name : shadowhash_samples::kMalformed) {
            installUsers(sample(name));
            gLog.clear();
            assert(unlockDevice(lw, -3, "secret") == kIOReturnNotPermitted);
            assert(gLog.size() == 1 && gLog[0].find("no usable password record") != std::string::npos);
        }
        installUsers(sample("NoShadow"));
        assert(unlockDevice(lw, -3, "secret") == kIOReturnNotPermitted);
        installUsers(sample("User"));
        gFiles[kUsers + "/erhai.plist"].uid = 501;
        assert(unlockDevice(lw, -3, "secret") == kIOReturnNotPermitted);
        installUsers(sample("User"));
        gFiles[kUsers + "/erhai.plist"].mode = 0620;
        assert(unlockDevice(lw, -3, "secret") == kIOReturnNotPermitted);
        installUsers(sample("User"));
        gFiles[kUsers + "/erhai.plist"].bytes.resize(kMaxRecordBytes + 1);
        assert(unlockDevice(lw, -3, "secret") == kIOReturnNotPermitted);
        installUsers(sample("User"));
        gFiles[kUsers + "/twin.plist"] = MockFile{sample("User")};
        assert(unlockDevice(lw, -3, "secret") == kIOReturnNotPermitted);
        installUsers(sample("User"));
        gFiles.erase(kUsers);
        assert(unlockDevice(lw, -3, "secret") == kIOReturnNotPermitted);
        assert(lockState(widgets, -3) == kLocked);

        // The directory read across several VNOP_READDIR calls.
        installUsers(sample("User"));
        gReaddirMaxEntries = 1;
        assert(unlockDevice(lw, -3, "secret") == kIOReturnSuccess);
        gReaddirMaxEntries = 1000;
        takeMessages(service);
        agent->release();
    }

    // 1. bluetoothd (root + BluetoothServices -> kCapState): system state only; -501 state returns NotFound;
    //    key wrap/unwrap and keybag management return NotPermitted.
    IOUserClient *btClient = openAs(service, bluetoothd, 0);
    for (uint64_t bag : {uint64_t(0), static_cast<uint64_t>(static_cast<uint32_t>(-3)),
                         static_cast<uint64_t>(static_cast<int64_t>(-3))}) {
        uint64_t outScalar = 0;
        IOExternalMethodArguments lockArgs{&bag, 1, &outScalar, 1};
        assert(btClient->externalMethod(7, &lockArgs) == kIOReturnSuccess && outScalar == 4);
    }
    for (int64_t badBag : {int64_t(-2), int64_t(-501), int64_t(1)}) {
        uint64_t raw = static_cast<uint64_t>(badBag), outScalar = 0;
        IOExternalMethodArguments lockArgs{&raw, 1, &outScalar, 1};
        assert(btClient->externalMethod(7, &lockArgs) == kAksError);
    }
    {
        uint64_t uid501Bag = static_cast<uint64_t>(static_cast<int64_t>(-501));
        uint8_t stateBuf[256]{};
        for (uint32_t sel : {17u, 35u}) {
            IOExternalMethodArguments s{&uid501Bag, 1, nullptr, 0, stateBuf, sizeof(stateBuf)};
            assert(btClient->externalMethod(sel, &s) == kIOReturnNotFound);
        }
        uint64_t wrapIn[2] = {0, 7}, wrapOut = 0;
        uint8_t key[16]{1}, blob[32]{};
        IOExternalMethodArguments w{wrapIn, 2, &wrapOut, 1, blob, sizeof(blob), nullptr, 0, key, sizeof(key)};
        assert(btClient->externalMethod(10, &w) == kIOReturnNotPermitted);
        IOExternalMethodArguments u{wrapIn, 2, nullptr, 0, key, sizeof(key), nullptr, 0, blob, 24};
        assert(btClient->externalMethod(11, &u) == kIOReturnNotPermitted);
        for (uint32_t bagSel : {2u, 3u, 4u, 5u, 6u, 12u, 13u}) {
            IOExternalMethodArguments b{wrapIn, 1, &wrapOut, 1};
            assert(btClient->externalMethod(bagSel, &b) == kIOReturnNotPermitted);
        }
    }
    assert(btClient->clientClose() == kIOReturnSuccess && btClient->terminated);
    btClient->release();

    // 2. coreauthd (root UID 0 + access-keychain-keys -> kCapState | kCapKeys):
    //    querying -501 device state returns kIOReturnNotFound (keeping LocalAuthentication on OpenDirectory/acm_fastsim).
    {
        IOUserClient *ca = openAs(service, coreauthd, 0);
        uint64_t uid501Bag = static_cast<uint64_t>(static_cast<int64_t>(-501));
        uint8_t stateBuf[256]{};
        for (uint32_t sel : {17u, 35u}) {
            IOExternalMethodArguments s{&uid501Bag, 1, nullptr, 0, stateBuf, sizeof(stateBuf)};
            assert(ca->externalMethod(sel, &s) == kIOReturnNotFound);
        }
        uint64_t uid501 = 501, sysOut = 0;
        IOExternalMethodArguments gs{&uid501, 1, &sysOut, 1};
        assert(ca->externalMethod(14, &gs) == kIOReturnNotFound);
        ca->release();
    }

    // 3. System secd (root UID 0 + access-keychain-keys): system keybag works and remains bit-for-bit compatible
    //    with upstream 58e5461 / existing Bluetooth link-key blobs.
    IOUserClient *secd = openAs(service, systemSecd, 0);
    assert(secd->externalMethod(7, nullptr) == kAksError);

    for (uint32_t sel : {0u, 26u, 27u, 55u, 101u, 102u, 150u, 160u}) {
        IOExternalMethodArguments h{};
        assert(secd->externalMethod(sel, &h) == kIOReturnSuccess);
    }
    // Selector 150 rejects non-zero scalar or struct inputs.
    {
        uint64_t badIn = 1;
        IOExternalMethodArguments h1{&badIn, 1};
        assert(secd->externalMethod(150, &h1) == kIOReturnBadArgument);
        uint8_t extra[4]{};
        IOExternalMethodArguments h2{nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, extra, sizeof(extra)};
        assert(secd->externalMethod(150, &h2) == kIOReturnBadArgument);
    }
    for (uint32_t bagSel : {2u, 3u, 4u, 5u, 6u, 12u, 13u}) {
        uint64_t hIn[2] = {1, 501}, hOut = 0;
        IOExternalMethodArguments b{hIn, 1, &hOut, 1};
        assert(secd->externalMethod(bagSel, &b) == kIOReturnNotPermitted);
    }
    uint64_t sysOut = 99, devBag = static_cast<uint64_t>(static_cast<int64_t>(-3));
    uint64_t userBag = static_cast<uint64_t>(static_cast<int64_t>(-2));
    IOExternalMethodArguments getSys{&devBag, 1, &sysOut, 1};
    assert(secd->externalMethod(14, &getSys) == kIOReturnSuccess && sysOut == 0);
    IOExternalMethodArguments badSys{&userBag, 1, &sysOut, 1};
    assert(secd->externalMethod(14, &badSys) == kAksError);
    IOExternalMethodArguments badCache{&userBag, 1};
    assert(secd->externalMethod(160, &badCache) == kAksError);

    uint8_t stateBuf[256]{};
    for (uint32_t sel : {17u, 35u}) {
        uint64_t bag0 = 0;
        IOExternalMethodArguments s{&bag0, 1, nullptr, 0, stateBuf, sizeof(stateBuf)};
        assert(secd->externalMethod(sel, &s) == kIOReturnSuccess);
        std::map<std::string, int64_t> decoded;
        assert(decodeDerState(stateBuf, s.structureOutputSize, decoded));
        assert(decoded.size() == 10 && decoded["sls"] == 0 && decoded["ss"] == 4 && decoded["bh"] == 0);

        IOMemoryDescriptor desc;
        IOExternalMethodArguments d{&bag0, 1, nullptr, 0, nullptr, 0, &desc, 0};
        assert(secd->externalMethod(sel, &d) == kIOReturnSuccess && d.structureOutputDescriptorSize == s.structureOutputSize);
        assert(desc.prepared == 1 && desc.completed == 1);

        IOExternalMethodArguments uState{&userBag, 1, nullptr, 0, stateBuf, sizeof(stateBuf)};
        assert(secd->externalMethod(sel, &uState) == kAksError);
    }
    // Selector 142 (internal-state query): requires com.apple.keystore.info, exact 1 scalar input,
    // and honors readsDeviceLock() on -3/-6 as well as system bag 0 and user bag -uid.
    {
        uint64_t bag0 = 0;
        IOExternalMethodArguments internal{&bag0, 1, nullptr, 0, stateBuf, sizeof(stateBuf)};
        assert(secd->externalMethod(142, &internal) == kIOReturnSuccess);
        std::map<std::string, int64_t> decoded;
        assert(decodeDerState(stateBuf, internal.structureOutputSize, decoded));
        assert(decoded.size() == 10 && decoded["sls"] == 0 && decoded["ss"] == 4 && decoded["bh"] == 0);

        // Missing scalar input or extra scalar output is rejected.
        IOExternalMethodArguments bad0{nullptr, 0, nullptr, 0, stateBuf, sizeof(stateBuf)};
        assert(secd->externalMethod(142, &bad0) == kIOReturnBadArgument);
        uint64_t sOut = 0;
        IOExternalMethodArguments badOut{&bag0, 1, &sOut, 1, stateBuf, sizeof(stateBuf)};
        assert(secd->externalMethod(142, &badOut) == kIOReturnBadArgument);

        // access-keychain-keys without com.apple.keystore.info is denied selector 142.
        IOUserClient *noInfo = openAs(service, userSecd, 501);
        IOExternalMethodArguments denied142{&bag0, 1, nullptr, 0, stateBuf, sizeof(stateBuf)};
        assert(noInfo->externalMethod(142, &denied142) == kIOReturnNotPermitted);
        noInfo->release();

        // UID 501 caller with com.apple.keystore.info sees device lock state on -3 and -6.
        MockTask infoTask{false, {"com.apple.keystore.info"}};
        IOUserClient *info501 = openAs(service, infoTask, 501);
        IOUserClient *lw142 = openAs(service, loginwindow, 501);
        assert(lockDevice(lw142, -3, true) == kIOReturnSuccess);
        for (int64_t h : {int64_t(-3), int64_t(-6)}) {
            uint64_t raw = static_cast<uint64_t>(h);
            IOExternalMethodArguments q{&raw, 1, nullptr, 0, stateBuf, sizeof(stateBuf)};
            assert(info501->externalMethod(142, &q) == kIOReturnSuccess);
            decoded.clear();
            assert(decodeDerState(stateBuf, q.structureOutputSize, decoded));
            assert(decoded["sls"] == 1);
        }
        assert(unlockDevice(lw142, -3, "secret") == kIOReturnSuccess);
        {
            uint64_t raw = static_cast<uint64_t>(static_cast<int64_t>(-3));
            IOExternalMethodArguments q{&raw, 1, nullptr, 0, stateBuf, sizeof(stateBuf)};
            assert(info501->externalMethod(142, &q) == kIOReturnSuccess);
            decoded.clear();
            assert(decodeDerState(stateBuf, q.structureOutputSize, decoded));
            assert(decoded["sls"] == 0);
        }
        lw142->release();
        info501->release();
    }

    // Missing or all-zero unique-chip-id refuses key derivation with kAksError.
    gChosenChipId.data.assign(8, 0);
    uint64_t wrapIn[2] = {0, 7}, wrapOut = 0;
    uint8_t plain40[40], blob[64]{}, back[64]{};
    for (size_t i = 0; i < sizeof(plain40); ++i)
        plain40[i] = static_cast<uint8_t>(i);
    {
        IOExternalMethodArguments w{wrapIn, 2, &wrapOut, 1, blob, sizeof(blob), nullptr, 0, plain40, sizeof(plain40)};
        assert(secd->externalMethod(10, &w) == kAksError);
    }

    // Upstream 58e5461 system-bag compatibility + identity binding + tamper rejection.
    gChosenChipId.data = {1, 2, 3, 4, 5, 6, 7, 8};
    {
        IOExternalMethodArguments w{wrapIn, 2, &wrapOut, 1, blob, sizeof(blob), nullptr, 0, plain40, sizeof(plain40)};
        assert(secd->externalMethod(10, &w) == kIOReturnSuccess && w.structureOutputSize == 48 && wrapOut == 7);
        assert(hex(blob, 48) == kExpectedBlob);

        IOExternalMethodArguments u{wrapIn, 2, nullptr, 0, back, sizeof(back), nullptr, 0, blob, 48};
        assert(secd->externalMethod(11, &u) == kIOReturnSuccess && u.structureOutputSize == 40);
        assert(std::memcmp(back, plain40, 40) == 0);

        for (size_t pos : {size_t(0), size_t(7), size_t(8), size_t(47)}) {
            blob[pos] ^= 1;
            IOExternalMethodArguments bad{wrapIn, 2, nullptr, 0, back, sizeof(back), nullptr, 0, blob, 48};
            assert(secd->externalMethod(11, &bad) == kAksError);
            blob[pos] ^= 1;
        }

        // Changing /chosen/unique-chip-id invalidates previously wrapped blobs.
        gChosenChipId.data[0] = 9;
        IOExternalMethodArguments wrongId{wrapIn, 2, nullptr, 0, back, sizeof(back), nullptr, 0, blob, 48};
        assert(secd->externalMethod(11, &wrongId) == kAksError);
        gChosenChipId.data[0] = 1;

        uint8_t uuid[16]{};
        uint64_t bag0 = 0;
        IOExternalMethodArguments idArgs{&bag0, 1, nullptr, 0, uuid, sizeof(uuid)};
        assert(secd->externalMethod(23, &idArgs) == kIOReturnSuccess && hex(uuid, 16) == kExpectedUuid);

        uint64_t genOut = 9;
        IOExternalMethodArguments genArgs{wrapIn, 2, &genOut, 1};
        assert(secd->externalMethod(40, &genArgs) == kIOReturnSuccess && genOut == 0);
    }

    // Round-trip boundary lengths (1, 33, 256) and reject user bags & unsupported selectors for root secd.
    uint8_t large[257]{}, wrapped[300]{}, recovered[300]{};
    for (size_t n : {size_t(1), size_t(33), size_t(256)}) {
        for (size_t i = 0; i < n; ++i)
            large[i] = static_cast<uint8_t>(i * 5 + 1);
        IOExternalMethodArguments w{wrapIn, 2, &wrapOut, 1, wrapped, sizeof(wrapped), nullptr, 0, large, static_cast<uint32_t>(n)};
        assert(secd->externalMethod(10, &w) == kIOReturnSuccess && w.structureOutputSize == n + 8);
        IOExternalMethodArguments u{wrapIn, 2, nullptr, 0, recovered, sizeof(recovered), nullptr, 0, wrapped, w.structureOutputSize};
        assert(secd->externalMethod(11, &u) == kIOReturnSuccess && u.structureOutputSize == n);
        assert(std::memcmp(recovered, large, n) == 0);
    }
    for (int64_t badBag : {int64_t(-2), int64_t(-501), int64_t(1)}) {
        uint64_t userWrap[2] = {static_cast<uint64_t>(badBag), 7}, genOut = 0;
        IOExternalMethodArguments w{userWrap, 2, &wrapOut, 1, wrapped, sizeof(wrapped), nullptr, 0, plain40, sizeof(plain40)};
        assert(secd->externalMethod(10, &w) == kAksError);
        IOExternalMethodArguments u{userWrap, 2, nullptr, 0, back, sizeof(back), nullptr, 0, blob, 48};
        assert(secd->externalMethod(11, &u) == kAksError);
        IOExternalMethodArguments idArgs{&userWrap[0], 1, nullptr, 0, back, 16};
        assert(secd->externalMethod(23, &idArgs) == kAksError);
        IOExternalMethodArguments genArgs{userWrap, 2, &genOut, 1};
        assert(secd->externalMethod(40, &genArgs) == kAksError);
    }
    for (uint32_t sel : {1u, 16u, 18u, 36u, 73u, 79u, 83u, 86u, 1000u}) {
        IOExternalMethodArguments x{wrapIn, 2, &wrapOut, 1, stateBuf, sizeof(stateBuf)};
        assert(secd->externalMethod(sel, &x) == kAksError);
    }
    for (uint32_t fvSel : {74u, 75u, 76u, 77u, 78u, 84u, 85u}) {
        IOExternalMethodArguments x{wrapIn, 2, &wrapOut, 1, stateBuf, sizeof(stateBuf)};
        assert(secd->externalMethod(fvSel, &x) == kIOReturnNotPermitted);
    }

    // 4. Per-user session secd (UID 501 & UID 502): deterministic single bag per UID, class & UID isolation.
    IOUserClient *secd501 = openAs(service, userSecd, 501);
    IOUserClient *secd502 = openAs(service, userSecd, 502);
    const uint64_t hSession = static_cast<uint64_t>(static_cast<int64_t>(-2));
    const uint64_t h501 = static_cast<uint64_t>(static_cast<int64_t>(-501));
    const uint64_t h502 = static_cast<uint64_t>(static_cast<int64_t>(-502));
    uint8_t uuid501a[16]{}, uuid501b[16]{}, uuid502[16]{}, wrapped501[64]{}, wrapped501c6[64]{};
    {
        IOExternalMethodArguments a{&hSession, 1, nullptr, 0, uuid501a, sizeof(uuid501a)};
        IOExternalMethodArguments b{&h501, 1, nullptr, 0, uuid501b, sizeof(uuid501b)};
        IOExternalMethodArguments c{&h502, 1, nullptr, 0, uuid502, sizeof(uuid502)};
        assert(secd501->externalMethod(23, &a) == kIOReturnSuccess);
        assert(secd501->externalMethod(23, &b) == kIOReturnSuccess);
        assert(secd502->externalMethod(23, &c) == kIOReturnSuccess);
        assert(std::memcmp(uuid501a, uuid501b, 16) == 0);
        assert(std::memcmp(uuid501a, uuid502, 16) != 0);
        assert(hex(uuid501a, 16) != kExpectedUuid);

        // Wrap via -2 (class 7 and class 6), unwrap via -501; reject cross-class and cross-UID unwrap.
        uint64_t wIn7[2] = {hSession, 7}, wIn6[2] = {hSession, 6}, uIn501[2] = {h501, 7}, uIn502[2] = {h502, 7};
        IOExternalMethodArguments w7{wIn7, 2, &wrapOut, 1, wrapped501, sizeof(wrapped501), nullptr, 0, plain40, 40};
        IOExternalMethodArguments w6{wIn6, 2, &wrapOut, 1, wrapped501c6, sizeof(wrapped501c6), nullptr, 0, plain40, 40};
        assert(secd501->externalMethod(10, &w7) == kIOReturnSuccess && w7.structureOutputSize == 48 && wrapOut == 7);
        assert(secd501->externalMethod(10, &w6) == kIOReturnSuccess && w6.structureOutputSize == 48 && wrapOut == 6);
        assert(std::memcmp(wrapped501, wrapped501c6, 48) != 0);
        assert(std::memcmp(wrapped501, blob, 48) != 0);

        IOExternalMethodArguments u501{uIn501, 2, nullptr, 0, back, sizeof(back), nullptr, 0, wrapped501, 48};
        assert(secd501->externalMethod(11, &u501) == kIOReturnSuccess && u501.structureOutputSize == 40);
        assert(std::memcmp(back, plain40, 40) == 0);

        IOExternalMethodArguments wrongClass{wIn6, 2, nullptr, 0, back, sizeof(back), nullptr, 0, wrapped501, 48};
        assert(secd501->externalMethod(11, &wrongClass) == kAksError);
        IOExternalMethodArguments crossUid{uIn502, 2, nullptr, 0, back, sizeof(back), nullptr, 0, wrapped501, 48};
        assert(secd502->externalMethod(11, &crossUid) == kAksError);
        // UID 501 cannot access UID 502's handle; device state returns kIOReturnNotFound.
        IOExternalMethodArguments badOther{&h502, 1, nullptr, 0, stateBuf, sizeof(stateBuf)};
        assert(secd501->externalMethod(17, &badOther) == kIOReturnNotFound);
        assert(secd501->externalMethod(35, &badOther) == kIOReturnNotFound);

        // UID 501 device state reports signed negative bh = -501 and sls = 0.
        IOExternalMethodArguments ownState{&h501, 1, nullptr, 0, stateBuf, sizeof(stateBuf)};
        assert(secd501->externalMethod(35, &ownState) == kIOReturnSuccess);
        std::map<std::string, int64_t> decoded;
        assert(decodeDerState(stateBuf, ownState.structureOutputSize, decoded));
        assert(decoded["sls"] == 0 && decoded["bh"] == -501);

        // aks_get_system(-3) and aks_get_system(501) return sign-extended -501 for UID 501 secd.
        uint64_t outH = 0, reqSelf = 501, reqOther = 502;
        IOExternalMethodArguments gs1{&devBag, 1, &outH, 1};
        assert(secd501->externalMethod(14, &gs1) == kIOReturnSuccess && static_cast<int64_t>(outH) == -501);
        IOExternalMethodArguments gs2{&reqSelf, 1, &outH, 1};
        assert(secd501->externalMethod(14, &gs2) == kIOReturnSuccess && static_cast<int64_t>(outH) == -501);
        IOExternalMethodArguments gs3{&reqOther, 1, &outH, 1};
        assert(secd501->externalMethod(14, &gs3) == kIOReturnNotFound);
    }

    // 5. applekeystored (root UID 0 + domain.select + config.set.user_uuid -> kCapState | kCapBags):
    //    first-boot create/save/set_system/unload lifecycle, lock/unlock gating, and no wrap/unwrap privilege.
    IOUserClient *aksd = openAs(service, applekeystored, 0);
    uint8_t userKbBlob[32]{};
    size_t userKbLen = 0;
    {
        // applekeystored cannot wrap or unwrap keys.
        uint64_t wIn[2] = {h501, 7};
        IOExternalMethodArguments w{wIn, 2, &wrapOut, 1, wrapped, sizeof(wrapped), nullptr, 0, plain40, 40};
        assert(aksd->externalMethod(10, &w) == kIOReturnNotPermitted);
        IOExternalMethodArguments u{wIn, 2, nullptr, 0, back, sizeof(back), nullptr, 0, wrapped501, 48};
        assert(aksd->externalMethod(11, &u) == kIOReturnNotPermitted);

        // Before registration, aks_get_system(501) and device_state(-501) return NotFound.
        uint64_t req501 = 501, outH = 0;
        IOExternalMethodArguments gs{&req501, 1, &outH, 1};
        assert(aksd->externalMethod(14, &gs) == kIOReturnNotFound);
        IOExternalMethodArguments ds0{&h501, 1, nullptr, 0, stateBuf, sizeof(stateBuf)};
        assert(aksd->externalMethod(35, &ds0) == kIOReturnNotFound);

        // Create -> save (before set_system, unbound) -> set_system(1, 501) -> unload(1).
        uint64_t createIn[6] = {1, 0, 0, 0, 0, 0}, stagedH = 0;
        IOExternalMethodArguments cr{createIn, 6, &stagedH, 1};
        assert(aksd->externalMethod(2, &cr) == kIOReturnSuccess && stagedH == 1);

        IOExternalMethodArguments sv{&stagedH, 1, nullptr, 0, userKbBlob, sizeof(userKbBlob)};
        assert(aksd->externalMethod(3, &sv) == kIOReturnSuccess && sv.structureOutputSize == kUserBlobBytes);
        userKbLen = sv.structureOutputSize;

        uint64_t setIn[4] = {stagedH, 501, 0, 0};
        IOExternalMethodArguments ss{setIn, 4};
        assert(aksd->externalMethod(5, &ss) == kIOReturnSuccess);

        IOExternalMethodArguments gsAfter{&req501, 1, &outH, 1};
        assert(aksd->externalMethod(14, &gsAfter) == kIOReturnSuccess && static_cast<int64_t>(outH) == -501);

        // Unloading staging handle 1 clears staging without unregistering -501.
        IOExternalMethodArguments unl{&stagedH, 1};
        assert(aksd->externalMethod(4, &unl) == kIOReturnSuccess);
        assert(aksd->externalMethod(4, &unl) == kAksError);
        assert(aksd->externalMethod(14, &gsAfter) == kIOReturnSuccess && static_cast<int64_t>(outH) == -501);

        // Locking -501 gates secd501 wrap/unwrap; unlocking restores it.
        IOExternalMethodArguments lk{&h501, 1};
        assert(aksd->externalMethod(13, &lk) == kIOReturnSuccess);
        uint64_t lockSt = 0;
        IOExternalMethodArguments ls{&h501, 1, &lockSt, 1};
        assert(aksd->externalMethod(7, &ls) == kIOReturnSuccess && lockSt == kLockedState);
        uint64_t uIn501[2] = {h501, 7};
        IOExternalMethodArguments blocked{uIn501, 2, nullptr, 0, back, sizeof(back), nullptr, 0, wrapped501, 48};
        assert(secd501->externalMethod(11, &blocked) == kAksError);

        uint64_t unlkIn[3] = {h501, 0, 0};
        IOExternalMethodArguments ulk{unlkIn, 3};
        assert(aksd->externalMethod(12, &ulk) == kIOReturnSuccess);
        assert(aksd->externalMethod(7, &ls) == kIOReturnSuccess && lockSt == kUnlockedSinceBoot);
        assert(secd501->externalMethod(11, &blocked) == kIOReturnSuccess && std::memcmp(back, plain40, 40) == 0);

        // No kMaxUserBags=16 cap: register 25 distinct UIDs (501..525) cleanly.
        for (uint32_t uid = 502; uid <= 525; ++uid) {
            uint64_t h = 0;
            IOExternalMethodArguments c{createIn, 6, &h, 1};
            assert(aksd->externalMethod(2, &c) == kIOReturnSuccess && h == 1);
            uint64_t si[4] = {h, uid, 0, 0};
            IOExternalMethodArguments s{si, 4};
            assert(aksd->externalMethod(5, &s) == kIOReturnSuccess);
            IOExternalMethodArguments u1{&h, 1};
            assert(aksd->externalMethod(4, &u1) == kIOReturnSuccess);
            uint64_t req = uid, got = 0;
            IOExternalMethodArguments g{&req, 1, &got, 1};
            assert(aksd->externalMethod(14, &g) == kIOReturnSuccess && static_cast<int64_t>(got) == -static_cast<int64_t>(uid));
        }

        // Concurrent queries across threads under IOLock (verified by ASan/UBSan).
        std::vector<std::thread> workers;
        for (int t = 0; t < 4; ++t) {
            workers.emplace_back([&]() {
                for (int iter = 0; iter < 50; ++iter) {
                    uint64_t uIn[2] = {h501, 7};
                    uint8_t outBuf[64]{};
                    IOExternalMethodArguments uReq{uIn, 2, nullptr, 0, outBuf, sizeof(outBuf), nullptr, 0, wrapped501, 48};
                    assert(secd501->externalMethod(11, &uReq) == kIOReturnSuccess);
                    assert(std::memcmp(outBuf, plain40, 40) == 0);
                }
            });
        }
        for (auto &th : workers)
            th.join();
    }

    secd->release();
    secd501->release();
    secd502->release();
    aksd->release();
    lw->release();
    widgets->release();
    btState->release();
    destroyService(service);

    // 6. Simulated reboot: fresh AppleKeyStore instance; applekeystored loads saved user.kb blob (via descriptor),
    //    calls set_system + unlock, and secd501 unwraps the pre-reboot blob bit-for-bit.
    auto *rebooted = new AppleKeyStore;
    assert(rebooted->init() && rebooted->start(nullptr));
    IOUserClient *aksd2 = openAs(rebooted, applekeystored, 0);
    IOUserClient *secd501r = openAs(rebooted, userSecd, 501);
    {
        // At boot the image restores the variable after the service starts; until then nothing writes it.
        IOUserClient *reader = openAs(rebooted, chronod, 501);
        IOUserClient *lw2 = openAs(rebooted, loginwindow, 501);
        const std::vector<uint8_t> saved = gNvram["sm8750-keystore-grace-period"];
        gNvram.erase("sm8750-keystore-grace-period");
        int64_t gp = -1, flags = -1;
        assert(getGracePeriod(reader, -3, gp, &flags) == kIOReturnSuccess && gp == 0 && flags == 1);
        assert(lockDevice(lw2, -3, false) == kIOReturnSuccess && !gNvram.count("sm8750-keystore-grace-period"));
        gNvram["sm8750-keystore-grace-period"] = saved;
        assert(getGracePeriod(reader, -3, gp) == kIOReturnSuccess && gp == 300);
        assert(lockState(reader, -3) == kNeverUnlocked && unlockDevice(lw2, -3, nullptr) == kIOReturnNotPermitted);
        assert(unlockDevice(lw2, -3, "renewed") == kIOReturnNotPermitted && lockState(reader, -3) == kNeverUnlocked);
        assert(unlockDevice(lw2, -3, "secret") == kIOReturnSuccess && lockState(reader, -3) == kUnlocked);
        reader->release();
        lw2->release();
    }
    {
        // Reject tampered user.kb blob and wrong-device user.kb blob.
        userKbBlob[userKbLen - 1] ^= 1;
        uint64_t badH = 0;
        IOExternalMethodArguments badLoad{nullptr, 0, &badH, 1, nullptr, 0, nullptr, 0, userKbBlob, static_cast<uint32_t>(userKbLen)};
        assert(aksd2->externalMethod(6, &badLoad) == kAksError);
        userKbBlob[userKbLen - 1] ^= 1;

        gChosenChipId.data[0] ^= 1;
        assert(aksd2->externalMethod(6, &badLoad) == kAksError);
        gChosenChipId.data[0] ^= 1;

        // Load valid user.kb via structureInputDescriptor -> set_system(1, 501) -> starts locked -> unlock(-501).
        IOMemoryDescriptor inDesc;
        std::memcpy(inDesc.bytes, userKbBlob, userKbLen);
        inDesc.length = userKbLen;
        uint64_t loadedH = 0;
        IOExternalMethodArguments loadArgs{nullptr, 0, &loadedH, 1, nullptr, 0, nullptr, 0, nullptr, 0, &inDesc, static_cast<uint32_t>(userKbLen)};
        assert(aksd2->externalMethod(6, &loadArgs) == kIOReturnSuccess && loadedH == 1);
        assert(inDesc.prepared == 1 && inDesc.completed == 1);

        uint64_t setIn[4] = {loadedH, 501, 0, 0};
        IOExternalMethodArguments ss{setIn, 4};
        assert(aksd2->externalMethod(5, &ss) == kIOReturnSuccess);

        // Save bound blob for 501 and verify it cannot be bound to 502.
        uint8_t boundBlob[32]{};
        IOExternalMethodArguments sv501{&h501, 1, nullptr, 0, boundBlob, sizeof(boundBlob)};
        assert(aksd2->externalMethod(3, &sv501) == kIOReturnSuccess && sv501.structureOutputSize == kUserBlobBytes);

        // After load + set_system, bag starts locked until unlock_bag is called.
        IOExternalMethodArguments dsLocked{&h501, 1, nullptr, 0, stateBuf, sizeof(stateBuf)};
        assert(aksd2->externalMethod(35, &dsLocked) == kIOReturnSuccess);
        std::map<std::string, int64_t> decoded;
        assert(decodeDerState(stateBuf, dsLocked.structureOutputSize, decoded));
        assert(decoded["sls"] == 1 && decoded["bh"] == -501);

        uint64_t unlkIn[3] = {h501, 0, 0};
        IOExternalMethodArguments ulk{unlkIn, 3};
        assert(aksd2->externalMethod(12, &ulk) == kIOReturnSuccess);
        IOExternalMethodArguments unl{&loadedH, 1};
        assert(aksd2->externalMethod(4, &unl) == kIOReturnSuccess);

        // Pre-reboot secd501 blob unwraps cleanly after reboot!
        uint64_t uIn501[2] = {h501, 7};
        IOExternalMethodArguments u501{uIn501, 2, nullptr, 0, back, sizeof(back), nullptr, 0, wrapped501, 48};
        assert(secd501r->externalMethod(11, &u501) == kIOReturnSuccess && u501.structureOutputSize == 40);
        assert(std::memcmp(back, plain40, 40) == 0);

        // A UID-501-bound blob cannot be bound to UID 502 via set_system.
        uint64_t h2 = 0;
        IOExternalMethodArguments l2{nullptr, 0, &h2, 1, nullptr, 0, nullptr, 0, boundBlob, kUserBlobBytes};
        assert(aksd2->externalMethod(6, &l2) == kIOReturnSuccess && h2 == 1);
        uint64_t crossSet[4] = {h2, 502, 0, 0};
        IOExternalMethodArguments cs{crossSet, 4};
        assert(aksd2->externalMethod(5, &cs) == kAksError);
    }

    // 7. FileVault / SecureToken (selectors 74..78, 84, 85): gated on root + com.apple.keystore.filevault
    //    (plus com.apple.keystore.domain.select for selector 75 console-domain verification opts & 2).
    {
        auto fvSeq = [](std::initializer_list<std::vector<uint8_t>> items) {
            std::vector<uint8_t> body;
            for (const auto &it : items)
                derTlv(body, 0x04, it);
            std::vector<uint8_t> seq;
            derTlv(seq, 0x30, body);
            return seq;
        };
        auto decodeOneOctet = [](const uint8_t *p, size_t n, std::vector<uint8_t> &out) {
            DerSlice s[1];
            if (!parseDerOctetSeq(p, n, s, 1))
                return false;
            out.assign(s[0].data, s[0].data + s[0].len);
            return true;
        };
        auto bytesOf = [](const char *s) {
            return std::vector<uint8_t>(reinterpret_cast<const uint8_t *>(s),
                                        reinterpret_cast<const uint8_t *>(s) + std::strlen(s));
        };

        const std::vector<uint8_t> noParams;
        const std::vector<uint8_t> shortParams(16, 0);
        const std::vector<uint8_t> zeroParams(24, 0);
        const std::vector<uint8_t> overParams(25, 0);
        const std::vector<uint8_t> uuidA{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
        const std::vector<uint8_t> uuidB{16, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1};
        const std::vector<uint8_t> uuidTok{0xaa, 0xbb, 0xcc, 0xdd, 1, 2, 3, 4, 5, 6, 7, 8, 9, 0, 1, 2};
        const std::vector<uint8_t> pwA = bytesOf("user-alpha-pass");
        const std::vector<uint8_t> pwA2 = bytesOf("user-alpha-rotated");
        const std::vector<uint8_t> pwB = bytesOf("user-beta-pass");
        const std::vector<uint8_t> pwWrong = bytesOf("wrong-password");

        // Non-root laRemote has com.apple.keystore.filevault without admin privilege -> refused on all 7 selectors.
        IOUserClient *nonRootFv = openAs(rebooted, laRemote, 501);
        IOUserClient *noEntFv = openAs(rebooted, loginwindow, 0);
        for (IOUserClient *denied : {nonRootFv, noEntFv}) {
            uint64_t sIn[4]{}, sOut = 0;
            uint8_t oBuf[256]{};
            for (uint32_t sel : {74u, 75u, 76u, 77u, 78u, 84u, 85u}) {
                IOExternalMethodArguments a{sIn, 4, &sOut, 1, oBuf, sizeof(oBuf)};
                assert(denied->externalMethod(sel, &a) == kIOReturnNotPermitted);
            }
        }
        nonRootFv->release();
        noEntFv->release();

        IOUserClient *od = openAs(rebooted, opendirectoryd, 0);
        IOUserClient *apfsClient = openAs(rebooted, apfs, 0);
        IOUserClient *authdClient = openAs(rebooted, authd, 0);

        // opendirectoryd (domain.select + filevault, no config.set.user_uuid) must stay denied on bag/key/state selectors.
        {
            uint64_t sIn[2] = {0, 7}, sOut = 0;
            uint8_t oBuf[64]{};
            for (uint32_t deniedSel : {2u, 10u, 14u}) {
                IOExternalMethodArguments da{sIn, 2, &sOut, 1, oBuf, sizeof(oBuf)};
                assert(od->externalMethod(deniedSel, &da) == kIOReturnNotPermitted);
            }
        }

        // aks_fv_get_size (78): verifier (2) and access token (1) return kFvBlobBytes via inline or descriptor input;
        // accepts params <= 24B, rejects > 24B, type 0/3, or high-32-bit garbage.
        {
            for (const auto &prm : {noParams, shortParams, zeroParams}) {
                const std::vector<uint8_t> inDer = fvSeq({prm});
                for (uint64_t type : {uint64_t(1), uint64_t(2)}) {
                    uint64_t sz = 0;
                    IOExternalMethodArguments a{&type, 1, &sz, 1, nullptr, 0, nullptr, 0,
                                                inDer.data(), static_cast<uint32_t>(inDer.size())};
                    assert(od->externalMethod(78, &a) == kIOReturnSuccess && sz == kFvBlobBytes);
                }
            }
            const std::vector<uint8_t> inDer = fvSeq({zeroParams});
            IOMemoryDescriptor inDesc;
            std::memcpy(inDesc.bytes, inDer.data(), inDer.size());
            inDesc.length = inDer.size();
            uint64_t t2 = 2, sz = 0;
            IOExternalMethodArguments da{&t2, 1, &sz, 1, nullptr, 0, nullptr, 0, nullptr, 0, &inDesc};
            assert(od->externalMethod(78, &da) == kIOReturnSuccess && sz == kFvBlobBytes &&
                   inDesc.prepared == 1 && inDesc.completed == 1);
            for (uint64_t badType : {uint64_t(0), uint64_t(3), (uint64_t(1) << 32) | 1}) {
                IOExternalMethodArguments bad{&badType, 1, &sz, 1, nullptr, 0, nullptr, 0,
                                              inDer.data(), static_cast<uint32_t>(inDer.size())};
                assert(od->externalMethod(78, &bad) == kIOReturnBadArgument);
            }
            const std::vector<uint8_t> badPrmDer = fvSeq({overParams});
            IOExternalMethodArguments bp{&t2, 1, &sz, 1, nullptr, 0, nullptr, 0,
                                         badPrmDer.data(), static_cast<uint32_t>(badPrmDer.size())};
            assert(od->externalMethod(78, &bp) == kIOReturnBadArgument);
        }

        // aks_fv_set_protection (84): ownership ops (16, 17) return kIOReturnUnsupportedMode (0xe00002e6);
        // unknown/non-ownership ops return kAksError; high-32-bit scalar garbage or op=3 non-zero flags -> BadArgument.
        {
            const std::vector<uint8_t> inDer = fvSeq({zeroParams, {}, {}, {}});
            for (uint64_t op : {uint64_t(16), uint64_t(17)}) {
                uint64_t sIn[4] = {op, 0, reinterpret_cast<uintptr_t>(inDer.data()), inDer.size()};
                IOExternalMethodArguments a{sIn, 4};
                assert(od->externalMethod(84, &a) == kIOReturnUnsupportedMode);
            }
            for (uint64_t op : {uint64_t(0), uint64_t(11), uint64_t(18), uint64_t(25), uint64_t(0xffffffffu)}) {
                uint64_t sIn[4] = {op, 0, reinterpret_cast<uintptr_t>(inDer.data()), inDer.size()};
                IOExternalMethodArguments a{sIn, 4};
                assert(od->externalMethod(84, &a) == kAksError);
            }
            uint64_t hiOp[4] = {(uint64_t(1) << 32) | 3, 0, reinterpret_cast<uintptr_t>(inDer.data()), inDer.size()};
            IOExternalMethodArguments aHiOp{hiOp, 4};
            assert(od->externalMethod(84, &aHiOp) == kIOReturnBadArgument);
            uint64_t hiFlags[4] = {17, uint64_t(1) << 32, reinterpret_cast<uintptr_t>(inDer.data()), inDer.size()};
            IOExternalMethodArguments aHiFlags{hiFlags, 4};
            assert(od->externalMethod(84, &aHiFlags) == kIOReturnBadArgument);
            uint64_t badFlags[4] = {3, 1, reinterpret_cast<uintptr_t>(inDer.data()), inDer.size()};
            IOExternalMethodArguments aBadFlags{badFlags, 4};
            assert(od->externalMethod(84, &aBadFlags) == kIOReturnBadArgument);
        }

        // aks_fv_new_verifier (76) -> verifierA for uuidA / pwA, empty-password verifier, and >128B / 1024B passwords.
        std::vector<uint8_t> verifierA, verifierEmpty;
        {
            const std::vector<uint8_t> inDer = fvSeq({noParams, pwA, uuidA});
            uint64_t sIn[3] = {0, reinterpret_cast<uintptr_t>(inDer.data()), inDer.size()};
            uint8_t outBuf[256]{};
            IOExternalMethodArguments a{sIn, 3, nullptr, 0, outBuf, sizeof(outBuf)};
            assert(od->externalMethod(76, &a) == kIOReturnSuccess);
            assert(decodeOneOctet(outBuf, a.structureOutputSize, verifierA) && verifierA.size() == kFvBlobBytes);

            const std::vector<uint8_t> emptyDer = fvSeq({noParams, {}, uuidA});
            uint64_t eIn[3] = {0, reinterpret_cast<uintptr_t>(emptyDer.data()), emptyDer.size()};
            IOExternalMethodArguments ea{eIn, 3, nullptr, 0, outBuf, sizeof(outBuf)};
            assert(od->externalMethod(76, &ea) == kIOReturnSuccess);
            assert(decodeOneOctet(outBuf, ea.structureOutputSize, verifierEmpty) && verifierEmpty.size() == kFvBlobBytes);

            // Password > SHA512_BLOCK_LENGTH (128) and at kMaxSecretBytes (1024) succeed; 1025 fails.
            const std::vector<uint8_t> pw1024(kMaxSecretBytes, 'Z');
            const std::vector<uint8_t> maxDer = fvSeq({shortParams, pw1024, uuidA});
            uint64_t mIn[3] = {0, reinterpret_cast<uintptr_t>(maxDer.data()), maxDer.size()};
            IOExternalMethodArguments ma{mIn, 3, nullptr, 0, outBuf, sizeof(outBuf)};
            assert(od->externalMethod(76, &ma) == kIOReturnSuccess);
            const std::vector<uint8_t> pw1025(kMaxSecretBytes + 1, 'Z');
            const std::vector<uint8_t> overDer = fvSeq({noParams, pw1025, uuidA});
            uint64_t oIn[3] = {0, reinterpret_cast<uintptr_t>(overDer.data()), overDer.size()};
            IOExternalMethodArguments oa{oIn, 3, nullptr, 0, outBuf, sizeof(outBuf)};
            assert(od->externalMethod(76, &oa) == kIOReturnBadArgument);
        }

        // aks_fv_new_access_token (74): bound token with verifierA+pwA, wrong password -> 0xe00002ce,
        // non-empty passcode with empty verifier rejected (no silent unbound downgrade), and unbound token.
        std::vector<uint8_t> boundToken, unboundToken, emptyBoundToken;
        {
            const std::vector<uint8_t> badDer = fvSeq({zeroParams, pwWrong, verifierA, uuidTok});
            uint64_t bIn[2] = {reinterpret_cast<uintptr_t>(badDer.data()), badDer.size()};
            uint8_t outBuf[256]{};
            IOExternalMethodArguments ba{bIn, 2, nullptr, 0, outBuf, sizeof(outBuf)};
            assert(od->externalMethod(74, &ba) == kIOReturnNotReadable);

            const std::vector<uint8_t> downgradeDer = fvSeq({zeroParams, pwA, {}, uuidTok});
            uint64_t dIn[2] = {reinterpret_cast<uintptr_t>(downgradeDer.data()), downgradeDer.size()};
            IOExternalMethodArguments da{dIn, 2, nullptr, 0, outBuf, sizeof(outBuf)};
            assert(od->externalMethod(74, &da) == kIOReturnBadArgument);

            const std::vector<uint8_t> inDer = fvSeq({zeroParams, pwA, verifierA, uuidTok});
            uint64_t sIn[2] = {reinterpret_cast<uintptr_t>(inDer.data()), inDer.size()};
            IOExternalMethodArguments a{sIn, 2, nullptr, 0, outBuf, sizeof(outBuf)};
            assert(od->externalMethod(74, &a) == kIOReturnSuccess);
            assert(decodeOneOctet(outBuf, a.structureOutputSize, boundToken) && boundToken.size() == kFvBlobBytes);

            const std::vector<uint8_t> eTokDer = fvSeq({zeroParams, {}, verifierEmpty, uuidTok});
            uint64_t eIn[2] = {reinterpret_cast<uintptr_t>(eTokDer.data()), eTokDer.size()};
            IOExternalMethodArguments ea{eIn, 2, nullptr, 0, outBuf, sizeof(outBuf)};
            assert(od->externalMethod(74, &ea) == kIOReturnSuccess);
            assert(decodeOneOctet(outBuf, ea.structureOutputSize, emptyBoundToken) &&
                   emptyBoundToken.size() == kFvBlobBytes);

            const std::vector<uint8_t> uDer = fvSeq({zeroParams, {}, {}, uuidTok});
            uint64_t uIn[2] = {reinterpret_cast<uintptr_t>(uDer.data()), uDer.size()};
            IOExternalMethodArguments ua{uIn, 2, nullptr, 0, outBuf, sizeof(outBuf)};
            assert(od->externalMethod(74, &ua) == kIOReturnSuccess);
            assert(decodeOneOctet(outBuf, ua.structureOutputSize, unboundToken) && unboundToken.size() == kFvBlobBytes);

            // Cross-type swap: passing an access token as verifier must fail with kAksError.
            const std::vector<uint8_t> swapDer = fvSeq({zeroParams, pwA, boundToken, uuidTok});
            uint64_t swIn[2] = {reinterpret_cast<uintptr_t>(swapDer.data()), swapDer.size()};
            IOExternalMethodArguments swa{swIn, 2, nullptr, 0, outBuf, sizeof(outBuf)};
            assert(od->externalMethod(74, &swa) == kAksError);
        }

        // aks_fv_get_blob_state (85): verify kt, id, kid(16), sr(8), flags (unbound bit 27), lockout=0,
        // descriptor I/O, and foreign >256B SEP blob rejection with kAksError (not BadArgument).
        auto checkBlobState = [&](IOUserClient *c, const std::vector<uint8_t> &b, int64_t wantKt, int64_t wantFlags,
                                  const std::vector<uint8_t> &wantId) {
            const std::vector<uint8_t> inDer = fvSeq({zeroParams, b});
            uint8_t outBuf[256]{};
            IOExternalMethodArguments a{nullptr, 0, nullptr, 0, outBuf, sizeof(outBuf), nullptr, 0,
                                        inDer.data(), static_cast<uint32_t>(inDer.size())};
            assert(c->externalMethod(85, &a) == kIOReturnSuccess);
            std::map<std::string, int64_t> ints;
            std::map<std::string, std::vector<uint8_t>> octs;
            assert(decodeDerDict(outBuf, a.structureOutputSize, ints, &octs));
            assert(ints["kt"] == wantKt && ints["f"] == wantFlags && ints["kv"] == 1);
            assert(ints["sfa"] == 0 && ints["sfao"] == 0 && ints["mua"] == 0 && ints["sb"] == 0 &&
                   ints["sbo"] == 0 && ints["vgsg"] == 0);
            assert(octs["id"] == wantId && octs["kid"].size() == 16 && octs["sr"].size() == 8);
            assert(std::memcmp(octs["sr"].data(), b.data() + kFvSaltOff, kFvSrBytes) == 0);
        };
        checkBlobState(od, verifierA, 2, 0, uuidA);
        checkBlobState(od, boundToken, 1, 0, uuidTok);
        checkBlobState(od, unboundToken, 1, static_cast<int64_t>(kFvFlagUnbound), uuidTok);
        {
            const std::vector<uint8_t> inDer = fvSeq({zeroParams, verifierA});
            IOMemoryDescriptor inDesc, outDesc;
            std::memcpy(inDesc.bytes, inDer.data(), inDer.size());
            inDesc.length = inDer.size();
            IOExternalMethodArguments da{nullptr, 0, nullptr, 0, nullptr, 0, &outDesc, 0, nullptr, 0, &inDesc};
            assert(od->externalMethod(85, &da) == kIOReturnSuccess && inDesc.prepared == 1 &&
                   inDesc.completed == 1 && outDesc.prepared == 1 && outDesc.completed == 1);
            std::map<std::string, int64_t> ints;
            std::map<std::string, std::vector<uint8_t>> octs;
            assert(decodeDerDict(outDesc.bytes, da.structureOutputDescriptorSize, ints, &octs) &&
                   ints["kt"] == 2);

            // Real Apple Silicon SEP blobs (~400B) exceed 256B and must fail with kAksError, not BadArgument.
            const std::vector<uint8_t> foreignSep(400, 0x5a);
            const std::vector<uint8_t> foreignDer = fvSeq({zeroParams, foreignSep});
            uint8_t outBuf[256]{};
            IOExternalMethodArguments fa{nullptr, 0, nullptr, 0, outBuf, sizeof(outBuf), nullptr, 0,
                                         foreignDer.data(), static_cast<uint32_t>(foreignDer.size())};
            assert(od->externalMethod(85, &fa) == kAksError);
        }

        // aks_fv_bind_access_token (84, op 3): bind unboundToken to verifierA's KEK; re-binding and swaps fail.
        std::vector<uint8_t> newlyBoundToken;
        {
            const std::vector<uint8_t> badPwDer = fvSeq({noParams, pwWrong, verifierA, unboundToken});
            uint64_t badIn[4] = {3, 0, reinterpret_cast<uintptr_t>(badPwDer.data()), badPwDer.size()};
            uint8_t outBuf[256]{};
            IOExternalMethodArguments ba{badIn, 4, nullptr, 0, outBuf, sizeof(outBuf)};
            assert(od->externalMethod(84, &ba) == kIOReturnNotReadable);

            const std::vector<uint8_t> bindDer = fvSeq({noParams, pwA, verifierA, unboundToken});
            uint64_t bIn[4] = {3, 0, reinterpret_cast<uintptr_t>(bindDer.data()), bindDer.size()};
            IOExternalMethodArguments a{bIn, 4, nullptr, 0, outBuf, sizeof(outBuf)};
            assert(od->externalMethod(84, &a) == kIOReturnSuccess);
            assert(decodeOneOctet(outBuf, a.structureOutputSize, newlyBoundToken) && newlyBoundToken.size() == kFvBlobBytes);
            checkBlobState(od, newlyBoundToken, 1, 0, uuidTok);

            const std::vector<uint8_t> rebindDer = fvSeq({noParams, pwA, verifierA, newlyBoundToken});
            uint64_t rbIn[4] = {3, 0, reinterpret_cast<uintptr_t>(rebindDer.data()), rebindDer.size()};
            IOExternalMethodArguments rba{rbIn, 4, nullptr, 0, outBuf, sizeof(outBuf)};
            assert(od->externalMethod(84, &rba) == kAksError);

            const std::vector<uint8_t> swapTokDer = fvSeq({noParams, pwA, verifierA, verifierA});
            uint64_t stIn[4] = {3, 0, reinterpret_cast<uintptr_t>(swapTokDer.data()), swapTokDer.size()};
            IOExternalMethodArguments sta{stIn, 4, nullptr, 0, outBuf, sizeof(outBuf)};
            assert(od->externalMethod(84, &sta) == kAksError);

            const std::vector<uint8_t> swapVerDer = fvSeq({noParams, pwA, boundToken, unboundToken});
            uint64_t svIn[4] = {3, 0, reinterpret_cast<uintptr_t>(swapVerDer.data()), swapVerDer.size()};
            IOExternalMethodArguments sva{svIn, 4, nullptr, 0, outBuf, sizeof(outBuf)};
            assert(od->externalMethod(84, &sva) == kAksError);
        }

        // aks_fv_verify_user_opts (75): right password, blank password, domain.select gating on opts & 2,
        // ACM rejection, wrong password, unbound token, cross-type swaps, and unrelated KEK verifier.
        auto verifyUser = [&](IOUserClient *c, const std::vector<uint8_t> &pw, const std::vector<uint8_t> &ver,
                              const std::vector<uint8_t> &tok, uint64_t opts = 2,
                              const std::vector<uint8_t> &acm = {}) {
            const std::vector<uint8_t> inDer = fvSeq({noParams, pw, ver, tok, acm});
            uint64_t sIn[3] = {reinterpret_cast<uintptr_t>(inDer.data()), inDer.size(), opts};
            uint8_t outBuf[64]{};
            IOExternalMethodArguments a{sIn, 3, nullptr, 0, outBuf, sizeof(outBuf)};
            const IOReturn rc = c->externalMethod(75, &a);
            if (rc == kIOReturnSuccess)
                assert(a.structureOutputSize == 2 && outBuf[0] == 0x30 && outBuf[1] == 0x00);
            return rc;
        };
        assert(verifyUser(od, pwA, verifierA, boundToken, 2) == kIOReturnSuccess);
        assert(verifyUser(od, pwA, verifierA, newlyBoundToken, 0) == kIOReturnSuccess);
        assert(verifyUser(od, {}, verifierEmpty, emptyBoundToken, 2) == kIOReturnSuccess);
        assert(verifyUser(od, pwWrong, verifierEmpty, emptyBoundToken, 2) == kIOReturnNotReadable);
        // Root + filevault without domain.select (apfs, authd): opts=0 allowed, console-domain opts=2 refused.
        assert(verifyUser(apfsClient, pwA, verifierA, boundToken, 0) == kIOReturnSuccess);
        assert(verifyUser(apfsClient, pwA, verifierA, boundToken, 2) == kIOReturnNotPermitted);
        assert(verifyUser(authdClient, pwA, verifierA, boundToken, 2) == kIOReturnNotPermitted);
        // Non-empty ACM context is refused even on a blank-password verifier (no SEP to validate ACM).
        assert(verifyUser(od, pwA, verifierA, boundToken, 2, {1, 2, 3, 4}) == kIOReturnNotPermitted);
        assert(verifyUser(od, {}, verifierEmpty, emptyBoundToken, 2, {1, 2, 3, 4}) == kIOReturnNotPermitted);
        assert(verifyUser(od, pwWrong, verifierA, boundToken) == kIOReturnNotReadable);
        assert(verifyUser(od, pwA, verifierA, unboundToken) == kIOReturnNotReadable);
        assert(verifyUser(od, {}, verifierEmpty, boundToken) == kIOReturnNotReadable);  // unrelated KEK
        assert(verifyUser(od, pwA, boundToken, verifierA) == kAksError);  // cross-type swap
        assert(verifyUser(od, pwA, verifierA, verifierA) == kAksError);   // verifier in token slot
        assert(verifyUser(od, pwA, verifierA, boundToken, (uint64_t(1) << 32) | 2) == kIOReturnBadArgument);
        apfsClient->release();
        authdClient->release();

        // aks_fv_rewrap_verifier (77): rotate user A password AND mint user B verifier sharing the same KEK.
        std::vector<uint8_t> verifierA2, verifierB;
        {
            const std::vector<uint8_t> badDer = fvSeq({noParams, pwWrong, verifierA, uuidA, pwA2});
            uint64_t bIn[2] = {reinterpret_cast<uintptr_t>(badDer.data()), badDer.size()};
            uint8_t outBuf[256]{};
            IOExternalMethodArguments ba{bIn, 2, nullptr, 0, outBuf, sizeof(outBuf)};
            assert(od->externalMethod(77, &ba) == kIOReturnNotReadable);

            const std::vector<uint8_t> swapDer = fvSeq({noParams, pwA, boundToken, uuidA, pwA2});
            uint64_t swIn[2] = {reinterpret_cast<uintptr_t>(swapDer.data()), swapDer.size()};
            IOExternalMethodArguments swa{swIn, 2, nullptr, 0, outBuf, sizeof(outBuf)};
            assert(od->externalMethod(77, &swa) == kAksError);

            const std::vector<uint8_t> rotDer = fvSeq({noParams, pwA, verifierA, uuidA, pwA2});
            uint64_t rIn[2] = {reinterpret_cast<uintptr_t>(rotDer.data()), rotDer.size()};
            IOExternalMethodArguments ra{rIn, 2, nullptr, 0, outBuf, sizeof(outBuf)};
            assert(od->externalMethod(77, &ra) == kIOReturnSuccess);
            assert(decodeOneOctet(outBuf, ra.structureOutputSize, verifierA2) && verifierA2.size() == kFvBlobBytes);

            const std::vector<uint8_t> bUserDer = fvSeq({noParams, pwA2, verifierA2, uuidB, pwB});
            uint64_t uIn[2] = {reinterpret_cast<uintptr_t>(bUserDer.data()), bUserDer.size()};
            IOExternalMethodArguments ua{uIn, 2, nullptr, 0, outBuf, sizeof(outBuf)};
            assert(od->externalMethod(77, &ua) == kIOReturnSuccess);
            assert(decodeOneOctet(outBuf, ua.structureOutputSize, verifierB) && verifierB.size() == kFvBlobBytes);
        }
        assert(verifyUser(od, pwA, verifierA2, boundToken) == kIOReturnNotReadable);
        assert(verifyUser(od, pwA2, verifierA2, boundToken) == kIOReturnSuccess);
        assert(verifyUser(od, pwB, verifierB, boundToken) == kIOReturnSuccess);
        assert(verifyUser(od, pwWrong, verifierB, boundToken) == kIOReturnNotReadable);
        checkBlobState(od, verifierB, 2, 0, uuidB);

        // Tampering any byte of verifier or access token is rejected; even if an attacker recomputes the outer
        // device MAC using public unique-chip-id, the Encrypt-then-MAC inner tag still rejects tampered ciphertext.
        for (size_t pos : {size_t(0), size_t(4), size_t(8), size_t(16), size_t(48), size_t(64), size_t(96), size_t(127)}) {
            verifierB[pos] ^= 1;
            const std::vector<uint8_t> stDer = fvSeq({zeroParams, verifierB});
            uint8_t outBuf[256]{};
            IOExternalMethodArguments st{nullptr, 0, nullptr, 0, outBuf, sizeof(outBuf), nullptr, 0,
                                         stDer.data(), static_cast<uint32_t>(stDer.size())};
            assert(od->externalMethod(85, &st) == kAksError);
            assert(verifyUser(od, pwB, verifierB, boundToken) == kAksError);
            verifierB[pos] ^= 1;

            boundToken[pos] ^= 1;
            assert(verifyUser(od, pwB, verifierB, boundToken) == kAksError);
            boundToken[pos] ^= 1;
        }
        {
            std::vector<uint8_t> forged = verifierB;
            forged[kFvWrappedOff] ^= 1;
            uint8_t dev[SHA256_DIGEST_LENGTH];
            assert(deviceKey(dev));
            fvDeviceMac(dev, forged.data(), forged.data() + kFvDevTagOff);
            assert(verifyUser(od, pwB, forged, boundToken) == kIOReturnNotReadable);
        }

        // Malformed / non-canonical / trailing / oversized DER, copyin fault, small outBuf, and missing chip-id.
        {
            const std::vector<uint8_t> truncDer{0x30, 0x05, 0x04, 0x01, 0xaa};
            uint64_t tIn[3] = {0, reinterpret_cast<uintptr_t>(truncDer.data()), truncDer.size()};
            uint8_t outBuf[256]{};
            IOExternalMethodArguments ta{tIn, 3, nullptr, 0, outBuf, sizeof(outBuf)};
            assert(od->externalMethod(76, &ta) == kIOReturnBadArgument);

            // Non-canonical DER lengths (0x81 0x06 and 0x82 0x00 0x80) rejected by derHeader.
            const std::vector<uint8_t> nonCanon{0x30, 0x81, 0x06, 0x04, 0x00, 0x04, 0x00, 0x04, 0x00};
            uint64_t ncIn[3] = {0, reinterpret_cast<uintptr_t>(nonCanon.data()), nonCanon.size()};
            IOExternalMethodArguments nca{ncIn, 3, nullptr, 0, outBuf, sizeof(outBuf)};
            assert(od->externalMethod(76, &nca) == kIOReturnBadArgument);
            std::vector<uint8_t> nonCanon82{0x30, 0x82, 0x00, 0x80};
            nonCanon82.resize(4 + 0x80, 0);
            uint64_t nc82In[3] = {0, reinterpret_cast<uintptr_t>(nonCanon82.data()), nonCanon82.size()};
            IOExternalMethodArguments nca82{nc82In, 3, nullptr, 0, outBuf, sizeof(outBuf)};
            assert(od->externalMethod(76, &nca82) == kIOReturnBadArgument);

            // Trailing byte after valid DER sequence rejected.
            std::vector<uint8_t> trailing = fvSeq({noParams, pwA, uuidA});
            trailing.push_back(0x00);
            uint64_t trIn[3] = {0, reinterpret_cast<uintptr_t>(trailing.data()), trailing.size()};
            IOExternalMethodArguments tra{trIn, 3, nullptr, 0, outBuf, sizeof(outBuf)};
            assert(od->externalMethod(76, &tra) == kIOReturnBadArgument);

            uint64_t overIn[3] = {0, reinterpret_cast<uintptr_t>(truncDer.data()), kMaxFvDerBytes + 1};
            IOExternalMethodArguments oa{overIn, 3, nullptr, 0, outBuf, sizeof(outBuf)};
            assert(od->externalMethod(76, &oa) == kIOReturnBadArgument);

            uint64_t faultIn[3] = {0, 0, 16};
            IOExternalMethodArguments fa{faultIn, 3, nullptr, 0, outBuf, sizeof(outBuf)};
            assert(od->externalMethod(76, &fa) == kIOReturnBadArgument);

            const std::vector<uint8_t> badUuid = fvSeq({noParams, pwA, {1, 2, 3}});
            uint64_t buIn[3] = {0, reinterpret_cast<uintptr_t>(badUuid.data()), badUuid.size()};
            IOExternalMethodArguments bua{buIn, 3, nullptr, 0, outBuf, sizeof(outBuf)};
            assert(od->externalMethod(76, &bua) == kIOReturnBadArgument);

            const std::vector<uint8_t> badParams = fvSeq({overParams, pwA, uuidA});
            uint64_t bpIn[3] = {0, reinterpret_cast<uintptr_t>(badParams.data()), badParams.size()};
            IOExternalMethodArguments bpa{bpIn, 3, nullptr, 0, outBuf, sizeof(outBuf)};
            assert(od->externalMethod(76, &bpa) == kIOReturnBadArgument);

            // Output buffer too small -> kIOReturnNoSpace; missing /chosen/unique-chip-id -> kAksError.
            const std::vector<uint8_t> validDer = fvSeq({noParams, pwA, uuidA});
            uint64_t vIn[3] = {0, reinterpret_cast<uintptr_t>(validDer.data()), validDer.size()};
            uint8_t tinyOut[8]{};
            IOExternalMethodArguments smallA{vIn, 3, nullptr, 0, tinyOut, sizeof(tinyOut)};
            assert(od->externalMethod(76, &smallA) == kIOReturnNoSpace);

            gHasChosen = false;
            IOExternalMethodArguments noChipA{vIn, 3, nullptr, 0, outBuf, sizeof(outBuf)};
            assert(od->externalMethod(76, &noChipA) == kAksError);
            gHasChosen = true;
        }

        // Persistence across service restart (same unique-chip-id succeeds; changed chip-id fails).
        od->release();
        auto *afterBoot = new AppleKeyStore;
        assert(afterBoot->init() && afterBoot->start(nullptr));
        IOUserClient *od2 = openAs(afterBoot, opendirectoryd, 0);
        assert(verifyUser(od2, pwA2, verifierA2, boundToken) == kIOReturnSuccess);
        assert(verifyUser(od2, pwB, verifierB, boundToken) == kIOReturnSuccess);
        checkBlobState(od2, boundToken, 1, 0, uuidTok);
        gChosenChipId.data[0] ^= 1;
        assert(verifyUser(od2, pwB, verifierB, boundToken) == kAksError);
        gChosenChipId.data[0] ^= 1;
        od2->release();
        destroyService(afterBoot);
    }

    // 8. Software EC & KEM reference keys (selector 43): gated on access-keychain-keys or sik.access;
    //    supports P-256 / P-384 and Kyber / ML-KEM oc/osgn/ock/okd/oke/odel/ovk/oskc; strictly rejects attestation ops.
    {
        auto refDict = [](const std::vector<std::pair<std::string, std::vector<uint8_t>>> &rawEntries) {
            std::vector<std::vector<uint8_t>> seqs;
            for (const auto &[k, valTlv] : rawEntries) {
                std::vector<uint8_t> body;
                derTlv(body, 0x0c, std::vector<uint8_t>(k.begin(), k.end()));
                body.insert(body.end(), valTlv.begin(), valTlv.end());
                std::vector<uint8_t> seq;
                derTlv(seq, 0x30, body);
                seqs.push_back(std::move(seq));
            }
            std::sort(seqs.begin(), seqs.end());
            std::vector<uint8_t> all;
            for (const auto &s : seqs)
                all.insert(all.end(), s.begin(), s.end());
            std::vector<uint8_t> out;
            derTlv(out, 0x31, all);
            return out;
        };
        auto derUtf8 = [](const std::string &s) {
            std::vector<uint8_t> out;
            derTlv(out, 0x0c, std::vector<uint8_t>(s.begin(), s.end()));
            return out;
        };
        auto derOct = [](const std::vector<uint8_t> &v) {
            std::vector<uint8_t> out;
            derTlv(out, 0x04, v);
            return out;
        };
        auto derInt = [](int64_t v) {
            uint8_t c[9];
            size_t n = derIntegerContent(v, c);
            std::vector<uint8_t> out;
            derTlv(out, 0x02, std::vector<uint8_t>(c, c + n));
            return out;
        };
        auto callSel43 = [](IOUserClient *c, int64_t bag, const std::vector<uint8_t> &inDer,
                            std::vector<uint8_t> &outDer, bool viaDesc = false) {
            uint64_t h = static_cast<uint64_t>(bag);
            outDer.clear();
            if (viaDesc) {
                IOMemoryDescriptor inD, outD;
                assert(inDer.size() <= sizeof(inD.bytes));
                std::memcpy(inD.bytes, inDer.data(), inDer.size());
                inD.length = inDer.size();
                IOExternalMethodArguments a{&h, 1, nullptr, 0, nullptr, 0, &outD, 0, nullptr, 0, &inD,
                                            static_cast<uint32_t>(inDer.size())};
                IOReturn rc = c->externalMethod(43, &a);
                if (rc == kIOReturnSuccess)
                    outDer.assign(outD.bytes, outD.bytes + a.structureOutputDescriptorSize);
                return rc;
            }
            std::vector<uint8_t> buf(8192, 0);
            IOExternalMethodArguments a{&h, 1, nullptr, 0, buf.data(), static_cast<uint32_t>(buf.size()), nullptr, 0,
                                        inDer.data(), static_cast<uint32_t>(inDer.size())};
            IOReturn rc = c->externalMethod(43, &a);
            if (rc == kIOReturnSuccess)
                outDer.assign(buf.data(), buf.data() + a.structureOutputSize);
            return rc;
        };
        auto unwrapOctet = [](const std::vector<uint8_t> &der, std::vector<uint8_t> &raw) {
            size_t at = 0, len = 0;
            uint8_t tag = 0;
            if (!derHeader(der.data(), der.size(), at, tag, len) || tag != 0x04 || at + len != der.size())
                return false;
            raw.assign(der.data() + at, der.data() + at + len);
            return true;
        };

        MockTask ctkdTask{false, {"com.apple.keystore.access-keychain-keys", "com.apple.keystore.sik.access"}};
        MockTask idsTask{false, {"com.apple.keystore.sik.access"}};
        IOUserClient *ctkd501 = openAs(rebooted, ctkdTask, 501);
        IOUserClient *ctkdSys = openAs(rebooted, ctkdTask, 259);  // _ctkd daemon (UID < 500)
        IOUserClient *ctkd502 = openAs(rebooted, ctkdTask, 502);
        IOUserClient *ids501 = openAs(rebooted, idsTask, 501);
        IOUserClient *deniedClient = openAs(rebooted, plainNonRoot, 501);

        const std::vector<uint8_t> edAcl = derOct({0x30, 0x06, 0x0c, 0x03, 'a', 'c', 'l', 0x00});
        const std::vector<uint8_t> create256 = refDict({
            {"o", derUtf8("oc")}, {"kt", derInt(4)}, {"bc", derInt(0x40000007LL)}, {"rko", derInt(0x10)},
            {"ed", edAcl},
        });
        std::vector<uint8_t> blob256, out;
        // Unauthorized caller refused; bad scalar counts refused; bad/cross-UID handles refused.
        assert(callSel43(deniedClient, -6, create256, out) == kIOReturnNotPermitted);
        {
            uint64_t two[2] = {0, 0}, sOut = 0;
            IOExternalMethodArguments badArgs{two, 2, &sOut, 1, nullptr, 0, nullptr, 0,
                                              create256.data(), static_cast<uint32_t>(create256.size())};
            assert(ctkd501->externalMethod(43, &badArgs) == kIOReturnBadArgument);
        }
        assert(callSel43(ctkd501, -502, create256, out) == kAksError);
        assert(callSel43(ctkdSys, -2, create256, out) == kAksError);
        // sik.access-only client (ids501) must NOT widen any other selector (including 142) and must be denied handle -6.
        assert(callSel43(ids501, -6, create256, out) == kIOReturnNotPermitted);
        for (uint32_t deniedSel : {2u, 3u, 4u, 5u, 6u, 8u, 9u, 10u, 11u, 12u, 13u, 14u, 15u, 23u, 32u, 40u,
                                   74u, 75u, 76u, 77u, 78u, 84u, 85u, 142u, 160u}) {
            uint64_t dummyIn[12]{}, dummyOut[2]{};
            uint8_t dummyBuf[64]{};
            IOExternalMethodArguments da{dummyIn, 1, dummyOut, 1, dummyBuf, sizeof(dummyBuf), nullptr, 0, dummyBuf, 16};
            assert(ids501->externalMethod(deniedSel, &da) == kIOReturnNotPermitted);
        }
        {
            const std::vector<uint8_t> gpDer = refDict({{"gp", derInt(60)}});
            uint64_t cfgIn[3] = {0, reinterpret_cast<uintptr_t>(gpDer.data()), gpDer.size()};
            IOExternalMethodArguments cfgA{cfgIn, 3};
            assert(ids501->externalMethod(30, &cfgA) == kIOReturnNotPermitted);
        }

        // Create P-256 ref-key via descriptor I/O on user bag (-3 -> UID 501), verify structure + echoed ed/rko.
        assert(callSel43(ctkd501, -3, create256, blob256, true) == kIOReturnSuccess);
        bool found = false;
        uint8_t tag = 0;
        DerSlice rkBody{}, rkTlv{}, edBody{}, edTlv{}, pubBody{}, pubTlv{};
        assert(derDictLookup(blob256.data(), blob256.size(), "rk", found, tag, rkBody, rkTlv) && found && tag == 0x31);
        assert(derDictLookup(blob256.data(), blob256.size(), "ed", found, tag, edBody, edTlv) && found);
        assert(edTlv.len == edAcl.size() && std::memcmp(edTlv.data, edAcl.data(), edAcl.size()) == 0);
        assert(derDictLookup(rkTlv.data, rkTlv.len, "pub", found, tag, pubBody, pubTlv) && found && tag == 0x04 &&
               pubBody.len == 65 && pubBody.data[0] == 0x04);
        std::vector<uint8_t> pub256(pubBody.data, pubBody.data + pubBody.len);

        // Sign digest ("osgn") via -501 and -2 (same UID 501 scope) and cross-verify with independent OpenSSL verify.
        uint8_t digest[32]{};
        for (size_t i = 0; i < sizeof(digest); ++i)
            digest[i] = static_cast<uint8_t>(0xa5 ^ i);
        const std::vector<uint8_t> signReq = refDict({
            {"o", derUtf8("osgn")}, {"rk", blob256}, {"d", derOct(std::vector<uint8_t>(digest, digest + 32))},
        });
        std::vector<uint8_t> sigDer, sigRaw;
        assert(callSel43(ctkd501, -501, signReq, sigDer, true) == kIOReturnSuccess);
        assert(unwrapOctet(sigDer, sigRaw) && sigRaw.size() >= 64 && sigRaw[0] == 0x30);
        {
            EVP_PKEY *pubKey = host_ccec::makeKey(&host_ccec::kCp256, pub256.data(), pub256.size(), nullptr, 0);
            assert(pubKey);
            EVP_PKEY_CTX *vctx = EVP_PKEY_CTX_new_from_pkey(nullptr, pubKey, nullptr);
            assert(vctx && EVP_PKEY_verify_init(vctx) > 0);
            assert(EVP_PKEY_verify(vctx, sigRaw.data(), sigRaw.size(), digest, sizeof(digest)) == 1);
            sigRaw[sigRaw.size() - 1] ^= 1;
            assert(EVP_PKEY_verify(vctx, sigRaw.data(), sigRaw.size(), digest, sizeof(digest)) != 1);
            EVP_PKEY_CTX_free(vctx);
            EVP_PKEY_free(pubKey);
        }
        // sik.access caller (identityservicesd, UID 501) can also sign via -2; UID 502 & system bag (-6) fail.
        assert(callSel43(ids501, -2, signReq, sigDer) == kIOReturnSuccess);
        assert(callSel43(ctkd502, -502, signReq, out) == kAksError);
        assert(callSel43(ctkd501, -6, signReq, out) == kAksError);

        // ECDH ("ock") against an independent OpenSSL P-256 peer: uncompressed (65B), compressed (33B), compact (32B).
        {
            host_ccec::Ctx peer{};
            assert(ccec_compact_generate_key(ccec_cp_256(), ccrng(nullptr), &peer) == 0);
            uint8_t peerFull[97]{};
            ccec_x963_export(1, peerFull, &peer);
            assert(peerFull[0] == 0x04);
            std::vector<uint8_t> peerUncomp(peerFull, peerFull + 65);
            std::vector<uint8_t> peerComp(33);
            peerComp[0] = (peerFull[64] & 1) ? 0x03 : 0x02;
            std::memcpy(peerComp.data() + 1, peerFull + 1, 32);
            std::vector<uint8_t> peerCompact(peerFull + 1, peerFull + 33);

            // Compute expected shared secret from peer's side using ref-key's public key.
            host_ccec::Ctx refPubCtx{};
            assert(ccec_x963_import_pub(ccec_cp_256(), pub256.size(), pub256.data(), &refPubCtx) == 0);
            uint8_t expectedSec[32]{};
            size_t expLen = sizeof(expectedSec);
            assert(ccecdh_compute_shared_secret(&peer, &refPubCtx, &expLen, expectedSec, ccrng(nullptr)) == 0 &&
                   expLen == 32);

            for (const auto &peerBytes : {peerUncomp, peerComp, peerCompact}) {
                const std::vector<uint8_t> ecdhReq = refDict({
                    {"o", derUtf8("ock")}, {"rk", blob256}, {"pub", derOct(peerBytes)},
                });
                std::vector<uint8_t> secDer, secRaw;
                assert(callSel43(ctkd501, -501, ecdhReq, secDer) == kIOReturnSuccess);
                assert(unwrapOctet(secDer, secRaw) && secRaw.size() == 32);
                assert(std::memcmp(secRaw.data(), expectedSec, 32) == 0);
            }
            const std::vector<uint8_t> badPeerReq = refDict({
                {"o", derUtf8("ock")}, {"rk", blob256}, {"pub", derOct({1, 2, 3})},
            });
            assert(callSel43(ctkd501, -501, badPeerReq, out) == kIOReturnBadArgument);
        }

        // Validate ("ovk"), delete ("odel"), and rewrap class ("oskc") over descriptor I/O too.
        assert(callSel43(ctkd501, -501, refDict({{"o", derUtf8("ovk")}, {"rk", blob256}}), out, true) ==
                   kIOReturnSuccess &&
               out.empty());
        assert(callSel43(ctkd501, -501, refDict({{"o", derUtf8("odel")}, {"rk", blob256}}), out, true) ==
                   kIOReturnSuccess &&
               out.empty());
        std::vector<uint8_t> blobReclassed;
        assert(callSel43(ctkd501, -501, refDict({{"o", derUtf8("oskc")}, {"rk", blob256}, {"bc", derInt(8)}}),
                         blobReclassed, true) == kIOReturnSuccess);
        // Verify oskc preserves "ed" and updates "bc" to 8, and rejects missing/invalid/WKU classes.
        {
            DerSlice rRkB{}, rRkT{}, rEdB{}, rEdT{}, rBcB{}, rBcT{};
            int64_t newBcVal = 0;
            assert(derDictLookup(blobReclassed.data(), blobReclassed.size(), "rk", found, tag, rRkB, rRkT) && found);
            assert(derDictLookup(blobReclassed.data(), blobReclassed.size(), "ed", found, tag, rEdB, rEdT) && found &&
                   rEdT.len == edAcl.size() && std::memcmp(rEdT.data, edAcl.data(), edAcl.size()) == 0);
            assert(derDictLookup(rRkT.data, rRkT.len, "bc", found, tag, rBcB, rBcT) && found && tag == 0x02 &&
                   decodeDerInt64(rBcB.data, rBcB.len, newBcVal) && newBcVal == 8);
            assert(callSel43(ctkd501, -501, refDict({{"o", derUtf8("oskc")}, {"rk", blob256}}), out) ==
                   kIOReturnBadArgument);
            assert(callSel43(ctkd501, -501, refDict({{"o", derUtf8("oskc")}, {"rk", blob256}, {"bc", derInt(0)}}),
                             out) == kIOReturnBadArgument);
            assert(callSel43(ctkd501, -501, refDict({{"o", derUtf8("oskc")}, {"rk", blob256}, {"bc", derInt(20)}}),
                             out) == kIOReturnNotPermitted);
            assert(callSel43(ctkd501, -501, refDict({{"o", derUtf8("oc")}, {"kt", derInt(4)}, {"bc", derInt(0)}}),
                             out) == kIOReturnBadArgument);
            assert(callSel43(ctkd501, -501, refDict({{"o", derUtf8("oc")}, {"kt", derInt(4)}, {"bc", derInt(20)}}),
                             out) == kIOReturnNotPermitted);
        }
        assert(callSel43(ctkd501, -501,
                         refDict({{"o", derUtf8("osgn")}, {"rk", blobReclassed},
                                  {"d", derOct(std::vector<uint8_t>(digest, digest + 32))}}),
                         sigDer) == kIOReturnSuccess);

        // Adversarial DER structure checks: bare inner dict, "ad" ACL smuggling, unknown keys, duplicate keys,
        // and tampering of every inner field (bc, kt, rko, kid, pub, pd, ed).
        {
            // Bare inner "rk" dict (without outer { "rk": ... } wrapper) must be rejected.
            std::vector<uint8_t> bareInner(rkTlv.data, rkTlv.data + rkTlv.len);
            assert(callSel43(ctkd501, -501, refDict({{"o", derUtf8("ovk")}, {"rk", bareInner}}), out) ==
                   kIOReturnBadArgument);

            // Key created without "ed": smuggling top-level "ad" (auth_data ACL fallback) or extra outer key fails.
            std::vector<uint8_t> blobNoEd;
            assert(callSel43(ctkd501, -501, refDict({{"o", derUtf8("oc")}, {"kt", derInt(4)}, {"bc", derInt(7)}}),
                             blobNoEd) == kIOReturnSuccess);
            DerSlice noEdRkB{}, noEdRkT{};
            assert(derDictLookup(blobNoEd.data(), blobNoEd.size(), "rk", found, tag, noEdRkB, noEdRkT) && found);
            std::vector<uint8_t> innerNoEd(noEdRkT.data, noEdRkT.data + noEdRkT.len);
            std::vector<uint8_t> smuggledAd = refDict({{"rk", innerNoEd}, {"ad", edAcl}});
            assert(callSel43(ctkd501, -501, refDict({{"o", derUtf8("ovk")}, {"rk", smuggledAd}}), out) ==
                   kIOReturnBadArgument);
            std::vector<uint8_t> extraOuter = refDict({{"rk", innerNoEd}, {"xx", derInt(1)}});
            assert(callSel43(ctkd501, -501, refDict({{"o", derUtf8("ovk")}, {"rk", extraOuter}}), out) ==
                   kIOReturnBadArgument);
            std::vector<uint8_t> dupOuter = refDict({{"rk", innerNoEd}, {"rk", innerNoEd}});
            assert(callSel43(ctkd501, -501, refDict({{"o", derUtf8("ovk")}, {"rk", dupOuter}}), out) ==
                   kIOReturnBadArgument);

            // Helper to parse inner rk dict into editable key->TLV map for field-level tamper & extra/dup key tests.
            auto extractInner = [&](const std::vector<uint8_t> &outerBlob) {
                std::vector<std::pair<std::string, std::vector<uint8_t>>> fields;
                DerSlice iB{}, iT{};
                assert(derDictLookup(outerBlob.data(), outerBlob.size(), "rk", found, tag, iB, iT) && found);
                size_t at = 0, sLen = 0;
                uint8_t t = 0;
                assert(derHeader(iT.data, iT.len, at, t, sLen) && t == 0x31);
                while (at < iT.len) {
                    size_t qLen = 0, kLen = 0, vLen = 0;
                    uint8_t vt = 0;
                    assert(derHeader(iT.data, iT.len, at, t, qLen) && t == 0x30);
                    const size_t qEnd = at + qLen;
                    assert(derHeader(iT.data, qEnd, at, t, kLen) && t == 0x0c);
                    std::string k(reinterpret_cast<const char *>(iT.data + at), kLen);
                    at += kLen;
                    const size_t vStart = at;
                    assert(derHeader(iT.data, qEnd, at, vt, vLen) && at + vLen == qEnd);
                    fields.emplace_back(std::move(k), std::vector<uint8_t>(iT.data + vStart, iT.data + qEnd));
                    at = qEnd;
                }
                return fields;
            };
            const auto baseFields = extractInner(blob256);
            // Unknown inner key and duplicate inner key rejected.
            {
                auto withExtra = baseFields;
                withExtra.emplace_back("zz", derInt(1));
                std::vector<uint8_t> badBlob = refDict({{"rk", refDict(withExtra)}, {"ed", edAcl}});
                assert(callSel43(ctkd501, -501, refDict({{"o", derUtf8("ovk")}, {"rk", badBlob}}), out) == kAksError);

                auto withDup = baseFields;
                withDup.emplace_back("kv", derInt(1));
                std::vector<uint8_t> dupBlob = refDict({{"rk", refDict(withDup)}, {"ed", edAcl}});
                assert(callSel43(ctkd501, -501, refDict({{"o", derUtf8("ovk")}, {"rk", dupBlob}}), out) == kAksError);
            }
            // Tampering each inner field (bc, kt, rko, kid, pub, pd) individually fails MAC verification.
            for (const char *fieldName : {"bc", "kt", "rko", "kid", "pub", "pd"}) {
                auto mod = baseFields;
                bool touched = false;
                for (auto &[k, v] : mod) {
                    if (k == fieldName) {
                        if (k == "bc")
                            v = derInt(8);
                        else if (k == "kt")
                            v = derInt(5);
                        else if (k == "rko")
                            v = derInt(0x11);
                        else
                            v.back() ^= 1;
                        touched = true;
                    }
                }
                assert(touched);
                std::vector<uint8_t> badBlob = refDict({{"rk", refDict(mod)}, {"ed", edAcl}});
                assert(callSel43(ctkd501, -501, refDict({{"o", derUtf8("ovk")}, {"rk", badBlob}}), out) == kAksError);
            }
            // Forged blobs carrying kt=6 or rko & 0x40 must return kAksUnsupported on all ref-key ops.
            for (const char *kind : {"kt6", "rko40"}) {
                auto mod = baseFields;
                for (auto &[k, v] : mod) {
                    if (std::strcmp(kind, "kt6") == 0 && k == "kt")
                        v = derInt(6);
                    if (std::strcmp(kind, "rko40") == 0 && k == "rko")
                        v = derInt(0x40);
                }
                std::vector<uint8_t> forged = refDict({{"rk", refDict(mod)}, {"ed", edAcl}});
                assert(callSel43(ctkd501, -501, refDict({{"o", derUtf8("ovk")}, {"rk", forged}}), out) ==
                       kAksUnsupported);
                assert(callSel43(ctkd501, -501, refDict({{"o", derUtf8("odel")}, {"rk", forged}}), out) ==
                       kAksUnsupported);
                assert(callSel43(ctkd501, -501, refDict({{"o", derUtf8("oskc")}, {"rk", forged}, {"bc", derInt(8)}}),
                                 out) == kAksUnsupported);
                assert(callSel43(ctkd501, -501,
                                 refDict({{"o", derUtf8("osgn")}, {"rk", forged},
                                          {"d", derOct(std::vector<uint8_t>(digest, digest + 32))}}),
                                 out) == kAksUnsupported);
                assert(callSel43(ctkd501, -501,
                                 refDict({{"o", derUtf8("ock")}, {"rk", forged}, {"pub", derOct(pub256)}}), out) ==
                       kAksUnsupported);
                assert(callSel43(ctkd501, -501,
                                 refDict({{"o", derUtf8("okd")}, {"rk", forged}, {"d", derOct(std::vector<uint8_t>(32, 1))}}),
                                 out) == kAksUnsupported);
                assert(callSel43(ctkd501, -501,
                                 refDict({{"o", derUtf8("oke")}, {"rk", forged}, {"pub", derOct(pub256)}}), out) ==
                       kAksUnsupported);
            }
        }

        // Tampering external data "ed" ACL fails MAC verification; stripping "ed" also fails MAC verification.
        {
            std::vector<uint8_t> tampered = blob256;
            const size_t aclPos = static_cast<size_t>(
                std::search(tampered.begin(), tampered.end(), edAcl.begin(), edAcl.end()) - tampered.begin());
            assert(aclPos < tampered.size());
            tampered[aclPos + edAcl.size() - 1] ^= 1;
            assert(callSel43(ctkd501, -501, refDict({{"o", derUtf8("ovk")}, {"rk", tampered}}), out) == kAksError);
            std::vector<uint8_t> stripped = refDict({{"rk", std::vector<uint8_t>(rkTlv.data, rkTlv.data + rkTlv.len)}});
            assert(callSel43(ctkd501, -501, refDict({{"o", derUtf8("ovk")}, {"rk", stripped}}), out) == kAksError);
        }

        // Handle 0 isolates UID >= 500 to caller's unlocked user bag (matches -3 / -uid) and blocks cross-UID & locked.
        {
            std::vector<uint8_t> blobH0;
            assert(callSel43(ctkd501, 0, create256, blobH0) == kIOReturnSuccess);
            const std::vector<uint8_t> signH0 = refDict({
                {"o", derUtf8("osgn")}, {"rk", blobH0}, {"d", derOct(std::vector<uint8_t>(digest, digest + 32))},
            });
            assert(callSel43(ctkd501, -501, signH0, sigDer) == kIOReturnSuccess);
            assert(callSel43(ctkd502, 0, signH0, out) == kAksError);
            assert(callSel43(ctkdSys, 0, signH0, out) == kAksError);
        }

        // Locked user bag blocks user ref-key operations on both -501 and 0 until unlocked.
        {
            IOExternalMethodArguments lk{&h501, 1};
            assert(aksd2->externalMethod(13, &lk) == kIOReturnSuccess);
            assert(callSel43(ctkd501, -501, signReq, out) == kAksError);
            assert(callSel43(ctkd501, 0, signReq, out) == kAksError);
            uint64_t unlkIn[3] = {h501, 0, 0};
            IOExternalMethodArguments ulk{unlkIn, 3};
            assert(aksd2->externalMethod(12, &ulk) == kIOReturnSuccess);
            assert(callSel43(ctkd501, -501, signReq, out) == kIOReturnSuccess);
            assert(callSel43(ctkd501, 0, signReq, out) == kIOReturnSuccess);
        }

        // Boundary inputs: ed at 4096 B (accepted) vs 4097 B (rejected), digest len 0 / 129, off-curve / wrong-curve peer.
        {
            // 0x04 0x82 0x0f 0xfc + 4092 bytes = exact 4096-byte TLV; + 4093 bytes = 4097-byte TLV.
            std::vector<uint8_t> ed4096 = derOct(std::vector<uint8_t>(4092, 0x42));
            std::vector<uint8_t> ed4097 = derOct(std::vector<uint8_t>(4093, 0x42));
            assert(ed4096.size() == 4096 && ed4097.size() == 4097);
            std::vector<uint8_t> bigBlob;
            assert(callSel43(ctkd501, -501,
                             refDict({{"o", derUtf8("oc")}, {"kt", derInt(4)}, {"bc", derInt(7)}, {"ed", ed4096}}),
                             bigBlob, true) == kIOReturnSuccess);
            assert(callSel43(ctkd501, -501, refDict({{"o", derUtf8("ovk")}, {"rk", bigBlob}}), out, true) ==
                   kIOReturnSuccess);
            assert(callSel43(ctkd501, -501,
                             refDict({{"o", derUtf8("oc")}, {"kt", derInt(4)}, {"bc", derInt(7)}, {"ed", ed4097}}),
                             out, true) == kIOReturnBadArgument);

            // Empty and oversized (> 128 B) digests rejected.
            assert(callSel43(ctkd501, -501, refDict({{"o", derUtf8("osgn")}, {"rk", blob256}, {"d", derOct({})}}),
                             out) == kIOReturnBadArgument);
            assert(callSel43(ctkd501, -501,
                             refDict({{"o", derUtf8("osgn")}, {"rk", blob256}, {"d", derOct(std::vector<uint8_t>(129, 1))}}),
                             out) == kIOReturnBadArgument);

            // Off-curve P-256 point (0x04 || zeros) and wrong-curve P-384 pubkey rejected by ock.
            std::vector<uint8_t> offCurve(65, 0);
            offCurve[0] = 0x04;
            assert(callSel43(ctkd501, -501,
                             refDict({{"o", derUtf8("ock")}, {"rk", blob256}, {"pub", derOct(offCurve)}}),
                             out) == kAksError);
            std::vector<uint8_t> wrongCurveLen(97, 0);
            wrongCurveLen[0] = 0x04;
            assert(callSel43(ctkd501, -501,
                             refDict({{"o", derUtf8("ock")}, {"rk", blob256}, {"pub", derOct(wrongCurveLen)}}),
                             out) == kIOReturnBadArgument);
        }

        // Compact EC key types kt=5 (P-256) and kt=8 (P-384) create + sign + verify.
        for (int64_t kt : {int64_t(5), int64_t(8)}) {
            const bool is384 = (kt == 8);
            const size_t primeBytes = is384 ? 48u : 32u;
            const size_t pubBytes = 1 + 2 * primeBytes;
            const ccec_cp *cp = is384 ? &host_ccec::kCp384 : &host_ccec::kCp256;
            std::vector<uint8_t> cBlob;
            assert(callSel43(ctkd501, -501, refDict({{"o", derUtf8("oc")}, {"kt", derInt(kt)}, {"bc", derInt(7)}}),
                             cBlob) == kIOReturnSuccess);
            DerSlice cRkB{}, cRkT{}, cPubB{}, cPubT{};
            assert(derDictLookup(cBlob.data(), cBlob.size(), "rk", found, tag, cRkB, cRkT) && found);
            assert(derDictLookup(cRkT.data, cRkT.len, "pub", found, tag, cPubB, cPubT) && found &&
                   cPubB.len == pubBytes);
            std::vector<uint8_t> d(primeBytes, 0x5c);
            assert(callSel43(ctkd501, -501, refDict({{"o", derUtf8("osgn")}, {"rk", cBlob}, {"d", derOct(d)}}),
                             sigDer) == kIOReturnSuccess);
            assert(unwrapOctet(sigDer, sigRaw));
            EVP_PKEY *pk = host_ccec::makeKey(cp, cPubB.data, cPubB.len, nullptr, 0);
            EVP_PKEY_CTX *vc = EVP_PKEY_CTX_new_from_pkey(nullptr, pk, nullptr);
            assert(pk && vc && EVP_PKEY_verify_init(vc) > 0 &&
                   EVP_PKEY_verify(vc, sigRaw.data(), sigRaw.size(), d.data(), d.size()) == 1);
            EVP_PKEY_CTX_free(vc);
            EVP_PKEY_free(pk);
        }

        // Software KEM reference keys: kt=9/10 (Kyber-768/1024) and kt=13/14 (ML-KEM-768/1024).
        // Verify oc -> oke (DER dict {d, ock}) -> okd (raw 32-byte secret) -> ovk / oskc / odel,
        // cross-UID rejection, invalid kt=11/12 rejection, and EC/KEM op mismatch rejection.
        {
            struct KemSpec {
                int64_t kt;
                size_t pubLen;
                size_t encLen;
            };
            const KemSpec specs[] = {
                {9, 1184, 1088},
                {10, 1568, 1568},
                {13, 1184, 1088},
                {14, 1568, 1568},
            };
            for (const KemSpec &s : specs) {
                std::vector<uint8_t> kBlob;
                assert(callSel43(ids501, -3,
                                 refDict({{"o", derUtf8("oc")}, {"kt", derInt(s.kt)}, {"bc", derInt(8)}}),
                                 kBlob, true) == kIOReturnSuccess);
                DerSlice kRkB{}, kRkT{}, kPubB{}, kPubT{};
                assert(derDictLookup(kBlob.data(), kBlob.size(), "rk", found, tag, kRkB, kRkT) && found);
                assert(derDictLookup(kRkT.data, kRkT.len, "pub", found, tag, kPubB, kPubT) && found &&
                       kPubB.len == s.pubLen);
                std::vector<uint8_t> kPub(kPubB.data, kPubB.data + kPubB.len);

                // Encapsulate ("oke") -> DER dict { "d": ct, "ock": secret }.
                std::vector<uint8_t> encDer;
                assert(callSel43(ids501, -3,
                                 refDict({{"o", derUtf8("oke")}, {"rk", kBlob}, {"pub", derOct(kPub)}}),
                                 encDer, true) == kIOReturnSuccess);
                DerSlice ctB{}, ctT{}, ssB{}, ssT{};
                assert(derDictLookup(encDer.data(), encDer.size(), "d", found, tag, ctB, ctT) && found &&
                       tag == 0x04 && ctB.len == s.encLen);
                assert(derDictLookup(encDer.data(), encDer.size(), "ock", found, tag, ssB, ssT) && found &&
                       tag == 0x04 && ssB.len == 32);
                std::vector<uint8_t> ct(ctB.data, ctB.data + ctB.len);
                std::vector<uint8_t> expectedSs(ssB.data, ssB.data + ssB.len);

                // Decapsulate ("okd") -> raw 32-byte shared secret (matching aks_ref_key_decapsulate ABI).
                std::vector<uint8_t> decSs;
                assert(callSel43(ids501, -3,
                                 refDict({{"o", derUtf8("okd")}, {"rk", kBlob}, {"d", derOct(ct)}}),
                                 decSs, true) == kIOReturnSuccess);
                assert(decSs == expectedSs);

                // Reclass ("oskc"), validate ("ovk"), decapsulate again, and delete ("odel").
                std::vector<uint8_t> kReclassed;
                assert(callSel43(ids501, -3,
                                 refDict({{"o", derUtf8("oskc")}, {"rk", kBlob}, {"bc", derInt(10)}}),
                                 kReclassed, true) == kIOReturnSuccess);
                assert(callSel43(ids501, -3, refDict({{"o", derUtf8("ovk")}, {"rk", kReclassed}}), out, true) ==
                       kIOReturnSuccess);
                decSs.clear();
                assert(callSel43(ids501, -3,
                                 refDict({{"o", derUtf8("okd")}, {"rk", kReclassed}, {"d", derOct(ct)}}),
                                 decSs, true) == kIOReturnSuccess);
                assert(decSs == expectedSs);
                assert(callSel43(ids501, -3, refDict({{"o", derUtf8("odel")}, {"rk", kReclassed}}), out, true) ==
                       kIOReturnSuccess);

                // Negative checks: wrong ciphertext length, wrong UID, EC ops on KEM key.
                assert(callSel43(ids501, -3,
                                 refDict({{"o", derUtf8("okd")}, {"rk", kBlob}, {"d", derOct({1, 2, 3})}}),
                                 out, true) == kIOReturnBadArgument);
                assert(callSel43(ctkd502, -502,
                                 refDict({{"o", derUtf8("okd")}, {"rk", kBlob}, {"d", derOct(ct)}}),
                                 out, true) == kAksError);
                assert(callSel43(ids501, -3,
                                 refDict({{"o", derUtf8("osgn")}, {"rk", kBlob},
                                          {"d", derOct(std::vector<uint8_t>(digest, digest + 32))}}),
                                 out, true) == kAksError);
                assert(callSel43(ids501, -3,
                                 refDict({{"o", derUtf8("ock")}, {"rk", kBlob}, {"pub", derOct(pub256)}}),
                                 out, true) == kAksError);
            }
            // Invalid 26C62 aks_key_type slots 11 and 12 stay rejected; KEM ops on EC key rejected.
            assert(callSel43(ctkd501, -501, refDict({{"o", derUtf8("oc")}, {"kt", derInt(11)}, {"bc", derInt(7)}}),
                             out) == kAksUnsupported);
            assert(callSel43(ctkd501, -501, refDict({{"o", derUtf8("oc")}, {"kt", derInt(12)}, {"bc", derInt(7)}}),
                             out) == kAksUnsupported);
            assert(callSel43(ctkd501, -501,
                             refDict({{"o", derUtf8("okd")}, {"rk", blob256}, {"d", derOct(std::vector<uint8_t>(32, 1))}}),
                             out) == kAksError);
            assert(callSel43(ctkd501, -501,
                             refDict({{"o", derUtf8("oke")}, {"rk", blob256}, {"pub", derOct(pub256)}}),
                             out) == kAksError);
        }

        // P-384 on system bag (-6 and _ctkd -3 -> scopeUid 0): create + sign + OpenSSL verify.
        {
            const std::vector<uint8_t> create384 = refDict({
                {"o", derUtf8("oc")}, {"kt", derInt(7)}, {"bc", derInt(4)},
            });
            std::vector<uint8_t> blob384;
            assert(callSel43(ctkdSys, -6, create384, blob384) == kIOReturnSuccess);
            assert(derDictLookup(blob384.data(), blob384.size(), "rk", found, tag, rkBody, rkTlv) && found);
            assert(derDictLookup(rkTlv.data, rkTlv.len, "pub", found, tag, pubBody, pubTlv) && found &&
                   pubBody.len == 97 && pubBody.data[0] == 0x04);
            uint8_t d48[48]{};
            for (size_t i = 0; i < sizeof(d48); ++i)
                d48[i] = static_cast<uint8_t>(i + 1);
            const std::vector<uint8_t> sign384 = refDict({
                {"o", derUtf8("osgn")}, {"rk", blob384}, {"d", derOct(std::vector<uint8_t>(d48, d48 + 48))},
            });
            assert(callSel43(ctkdSys, -3, sign384, sigDer) == kIOReturnSuccess);
            assert(unwrapOctet(sigDer, sigRaw));
            EVP_PKEY *pubKey = host_ccec::makeKey(&host_ccec::kCp384, pubBody.data, pubBody.len, nullptr, 0);
            EVP_PKEY_CTX *vctx = EVP_PKEY_CTX_new_from_pkey(nullptr, pubKey, nullptr);
            assert(pubKey && vctx && EVP_PKEY_verify_init(vctx) > 0);
            assert(EVP_PKEY_verify(vctx, sigRaw.data(), sigRaw.size(), d48, sizeof(d48)) == 1);
            EVP_PKEY_CTX_free(vctx);
            EVP_PKEY_free(pubKey);
        }

        // Hardware attestation ops and attestation key types / options stay strictly rejected (kAksUnsupported).
        for (const char *attestOp : {"oa", "osa", "osc", "oga", "oska", "oskc2", "oskgp", "osko", "osks"}) {
            const std::vector<uint8_t> req = refDict({{"o", derUtf8(attestOp)}, {"rk", blob256}});
            assert(callSel43(ctkd501, -6, req, out) == kAksUnsupported);
        }
        assert(callSel43(ctkd501, -6, refDict({{"o", derUtf8("oc")}, {"kt", derInt(6)}, {"bc", derInt(4)}}), out) ==
               kAksUnsupported);
        assert(callSel43(ctkd501, -6,
                         refDict({{"o", derUtf8("oc")}, {"kt", derInt(4)}, {"bc", derInt(4)}, {"rko", derInt(0x40)}}),
                         out) == kAksUnsupported);

        // Extra negative tests: oke with wrong-length pub, forged kt=6/rko&0x40 on okd/oke, undersized output.
        {
            std::vector<uint8_t> kBlobNeg;
            assert(callSel43(ids501, -3, refDict({{"o", derUtf8("oc")}, {"kt", derInt(10)}, {"bc", derInt(8)}}),
                             kBlobNeg, true) == kIOReturnSuccess);
            assert(callSel43(ids501, -3,
                             refDict({{"o", derUtf8("oke")}, {"rk", kBlobNeg}, {"pub", derOct({1, 2, 3})}}), out,
                             true) == kIOReturnBadArgument);

            // Undersized output buffer returns kIOReturnNoSpace on oc and osgn.
            uint64_t h501u = static_cast<uint64_t>(static_cast<int64_t>(-501));
            uint8_t tiny[4]{};
            IOExternalMethodArguments smallOc{&h501u, 1, nullptr, 0, tiny, sizeof(tiny), nullptr, 0,
                                              create256.data(), static_cast<uint32_t>(create256.size())};
            assert(ctkd501->externalMethod(43, &smallOc) == kIOReturnNoSpace);
            IOExternalMethodArguments smallSign{&h501u, 1, nullptr, 0, tiny, sizeof(tiny), nullptr, 0,
                                                signReq.data(), static_cast<uint32_t>(signReq.size())};
            assert(ctkd501->externalMethod(43, &smallSign) == kIOReturnNoSpace);
        }

        ctkd501->release();
        ctkdSys->release();
        ctkd502->release();
        ids501->release();
        deniedClient->release();
    }

    // com.apple.keystore.device.uuid (sharingd): allows reading the device keybag UUID (selector 23, bag 0)
    // while keeping user bags, get_system (selector 14), and key wrapping closed; selector 142 reads user bag -501.
    {
        MockTask sharingTask{false, {"com.apple.keystore.device.uuid"}};
        IOUserClient *sharingd = openAs(rebooted, sharingTask, 501);
        assert(sharingd);
        uint64_t bag0 = 0;
        uint8_t uuidOut[16]{};
        IOExternalMethodArguments u0{&bag0, 1, nullptr, 0, uuidOut, sizeof(uuidOut)};
        assert(sharingd->externalMethod(23, &u0) == kIOReturnSuccess && u0.structureOutputSize == 16);
        uint8_t expectedUuid[16]{};
        IOExternalMethodArguments uRef{&bag0, 1, nullptr, 0, expectedUuid, sizeof(expectedUuid)};
        assert(secd501r->externalMethod(23, &uRef) == kIOReturnSuccess && uRef.structureOutputSize == 16);
        assert(std::memcmp(uuidOut, expectedUuid, 16) == 0);

        uint64_t userBag = static_cast<uint64_t>(static_cast<int64_t>(-501));
        IOExternalMethodArguments uUser{&userBag, 1, nullptr, 0, uuidOut, sizeof(uuidOut)};
        assert(sharingd->externalMethod(23, &uUser) == kAksError);

        uint64_t sOut = 0;
        IOExternalMethodArguments gs{nullptr, 0, &sOut, 1, nullptr, 0};
        assert(sharingd->externalMethod(14, &gs) == kIOReturnNotPermitted);
        sharingd->release();

        MockTask infoOnly{false, {"com.apple.keystore.info"}};
        IOUserClient *info501 = openAs(rebooted, infoOnly, 501);
        uint8_t stBuf[160]{};
        IOExternalMethodArguments q501{&userBag, 1, nullptr, 0, stBuf, sizeof(stBuf)};
        assert(info501->externalMethod(142, &q501) == kAksNotFound);
        info501->release();

        MockTask infoKeys{false, {"com.apple.keystore.info", "com.apple.keystore.access-keychain-keys"}};
        IOUserClient *infoKeys501 = openAs(rebooted, infoKeys, 501);
        assert(infoKeys501->externalMethod(142, &q501) == kIOReturnSuccess);
        std::map<std::string, int64_t> dec;
        assert(decodeDerState(stBuf, q501.structureOutputSize, dec) && dec["bh"] == -501 && dec["sls"] == 0);
        uint64_t otherBag = static_cast<uint64_t>(static_cast<int64_t>(-502));
        IOExternalMethodArguments q502{&otherBag, 1, nullptr, 0, stBuf, sizeof(stBuf)};
        assert(infoKeys501->externalMethod(142, &q502) == kAksNotFound);
        infoKeys501->release();
    }

    secd501r->release();
    aksd2->release();
    destroyService(rebooted);
    return 0;
}
