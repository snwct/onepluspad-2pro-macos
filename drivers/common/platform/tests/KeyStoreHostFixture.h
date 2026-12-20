// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#define ERHAI_HOST_TEST 1
#include <algorithm>
#include <condition_variable>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/param_build.h>
#include <set>
#include <string>
#include <thread>
#include <vector>

using UInt32 = uint32_t;
using IOByteCount = size_t;
using IOReturn = int32_t;
using uid_t = uint32_t;

constexpr IOReturn kIOReturnSuccess = 0;
constexpr IOReturn kIOReturnError = static_cast<IOReturn>(0xe00002bc);
constexpr IOReturn kIOReturnNoMemory = static_cast<IOReturn>(0xe00002bd);
constexpr IOReturn kIOReturnVMError = static_cast<IOReturn>(0xe00002c0);
constexpr IOReturn kIOReturnNotPrivileged = static_cast<IOReturn>(0xe00002c1);
constexpr IOReturn kIOReturnBadArgument = static_cast<IOReturn>(0xe00002c2);
constexpr IOReturn kIOReturnNoSpace = static_cast<IOReturn>(0xe00002d6);
constexpr IOReturn kIOReturnNotReady = static_cast<IOReturn>(0xe00002d8);
constexpr IOReturn kIOReturnNotPermitted = static_cast<IOReturn>(0xe00002e2);
constexpr IOReturn kIOReturnNotReadable = static_cast<IOReturn>(0xe00002ce);
constexpr IOReturn kIOReturnUnsupportedMode = static_cast<IOReturn>(0xe00002e6);
constexpr IOReturn kIOReturnNotFound = static_cast<IOReturn>(0xe00002f0);
constexpr const char *kIOClientPrivilegeAdministrator = "root";

struct MockTask {
    bool admin = false;
    std::set<std::string> entitlements;
};
using task_t = MockTask *;

inline uid_t gCurrentUid = 0;
inline uid_t kauth_getuid() { return gCurrentUid; }

inline std::mutex gRandomMutex;
inline uint64_t gRandomState = 0x243f6a8885a308d3ULL;
inline void read_random(void *buf, unsigned int n)
{
    std::lock_guard<std::mutex> lock(gRandomMutex);
    auto *p = static_cast<uint8_t *>(buf);
    for (unsigned int i = 0; i < n; ++i) {
        gRandomState ^= gRandomState >> 12;
        gRandomState ^= gRandomState << 25;
        gRandomState ^= gRandomState >> 27;
        p[i] = static_cast<uint8_t>((gRandomState * 0x2545f4914f6cdd1dULL) >> 56);
    }
}

// The tests run caller and service in one address space, so a user address is a host pointer.
using user_addr_t = uint64_t;
inline int copyin(user_addr_t uaddr, void *kaddr, size_t len)
{
    if (!uaddr)
        return 14;  // EFAULT
    std::memcpy(kaddr, reinterpret_cast<const void *>(static_cast<uintptr_t>(uaddr)), len);
    return 0;
}

struct IOLock {
    std::mutex mu;
    std::condition_variable_any cv;
};
inline IOLock *IOLockAlloc() { return new IOLock; }
inline void IOLockFree(IOLock *l) { delete l; }
inline void IOLockLock(IOLock *l) { l->mu.lock(); }
inline void IOLockUnlock(IOLock *l) { l->mu.unlock(); }
constexpr UInt32 THREAD_UNINT = 0;
inline int IOLockSleep(IOLock *l, void *, UInt32) { l->cv.wait(l->mu); return 0; }
inline void IOLockWakeup(IOLock *l, void *, bool) { l->cv.notify_all(); }

// A thread call runs on a kernel thread; the tests run it on its own thread and mark that thread as the kernel task.
inline thread_local bool gInKernelTask = false;
using thread_call_param_t = void *;
using thread_call_func_t = void (*)(thread_call_param_t, thread_call_param_t);
struct thread_call {
    thread_call_func_t func;
    thread_call_param_t param0;
    bool delayed;
    uint64_t deadline;
};
using thread_call_t = thread_call *;
inline std::set<thread_call_t> gThreadCalls;
inline thread_call_t thread_call_allocate(thread_call_func_t func, thread_call_param_t param0)
{
    return *gThreadCalls.insert(new thread_call{func, param0, false, 0}).first;
}
inline bool thread_call_enter(thread_call_t call)
{
    std::thread([call] {
        gInKernelTask = true;
        call->func(call->param0, nullptr);
    }).join();
    return false;
}
inline bool thread_call_cancel(thread_call_t call)
{
    const bool was = call->delayed;
    call->delayed = false;
    return was;
}
inline bool thread_call_free(thread_call_t call)
{
    gThreadCalls.erase(call);
    delete call;
    return true;
}

// Nanoseconds. The absolute clock stops in sleep, the continuous one runs on.
constexpr uint64_t NSEC_PER_SEC = 1000000000ull;
inline uint64_t gContinuousTime = 1, gAbsoluteTime = 1;
inline uint64_t mach_continuous_time() { return gContinuousTime; }
inline uint64_t mach_absolute_time() { return gAbsoluteTime; }
inline void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *abs) { *abs = ns; }
inline void advanceAwake(uint64_t ns)
{
    gContinuousTime += ns;
    gAbsoluteTime += ns;
}
inline bool thread_call_enter1_delayed(thread_call_t call, thread_call_param_t, uint64_t deadline)
{
    const bool was = call->delayed;
    call->delayed = true;
    call->deadline = deadline;
    return was;
}
// Runs the delayed thread calls whose absolute deadline has passed, as the timer would.
inline void runDueThreadCalls()
{
    for (thread_call_t call : std::vector<thread_call_t>(gThreadCalls.begin(), gThreadCalls.end())) {
        if (call->delayed && call->deadline <= gAbsoluteTime) {
            call->delayed = false;
            thread_call_enter(call);
        }
    }
}

inline void *IOMallocZero(size_t n) { return std::calloc(1, n); }
inline void IOFree(void *p, size_t) { std::free(p); }
inline void *IOMallocData(size_t n) { return std::malloc(n); }
inline void IOFreeData(void *p, size_t) { std::free(p); }
// Log lines, kept so a test can check that none carries a password.
inline std::vector<std::string> gLog;
inline std::mutex gLogMutex;
inline void IOLog(const char *format, ...)
{
    char line[512];
    va_list args;
    va_start(args, format);
    std::vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    std::lock_guard<std::mutex> lock(gLogMutex);
    gLog.emplace_back(line);
}

class OSObject {
public:
    int refs = 1;
    virtual ~OSObject() = default;
    void retain() { ++refs; }
    virtual void release() { if (--refs == 0) delete this; }
};

class OSBoolean final : public OSObject {
public:
    void release() override {}
};
inline OSBoolean gTrueBoolean;
constexpr OSObject *kOSBooleanTrue = &gTrueBoolean;

class OSData final : public OSObject {
public:
    std::vector<uint8_t> data;
    size_t getLength() const { return data.size(); }
    const void *getBytesNoCopy() const { return data.empty() ? nullptr : data.data(); }
    static OSData *withBytes(const void *bytes, unsigned n)
    {
        auto *d = new OSData;
        d->data.assign(static_cast<const uint8_t *>(bytes), static_cast<const uint8_t *>(bytes) + n);
        return d;
    }
};

#define OSDynamicCast(type, obj) dynamic_cast<type *>(obj)

struct IORegistryPlane {};
inline const IORegistryPlane gDTPlane{};
inline const IORegistryPlane *gIODTPlane = &gDTPlane;

inline OSData gChosenChipId;
inline bool gHasChosen = true;
// NVRAM variables. They outlive a service instance, as the image keeps them across a restart.
inline std::map<std::string, std::vector<uint8_t>> gNvram;

class IORegistryEntry : public OSObject {
    bool fOptions = false;

public:
    static IORegistryEntry *fromPath(const char *path, const IORegistryPlane *)
    {
        auto *entry = new IORegistryEntry;
        entry->fOptions = std::strcmp(path, "/options") == 0;
        if (entry->fOptions || (gHasChosen && std::strcmp(path, "/chosen") == 0))
            return entry;
        delete entry;
        return nullptr;
    }
    OSObject *getProperty(const char *key)
    {
        if (!fOptions && std::strcmp(key, "unique-chip-id") == 0 && !gChosenChipId.data.empty())
            return &gChosenChipId;
        return nullptr;
    }
    // IODTNVRAM lets the kernel task, not a user's task, read and write variables.
    bool setProperty(const char *key, OSObject *value)
    {
        auto *data = dynamic_cast<OSData *>(value);
        if (!fOptions || !gInKernelTask || !data)
            return false;
        gNvram[key] = data->data;
        return true;
    }
    OSObject *copyProperty(const char *key) const
    {
        auto it = gNvram.find(key);
        if (!fOptions || !gInKernelTask || it == gNvram.end())
            return nullptr;
        auto *data = new OSData;
        data->data = it->second;
        return data;
    }
};

class OSDictionary : public OSObject {};

class IOMemoryDescriptor : public OSObject {
public:
    uint8_t bytes[16384]{};
    size_t length = sizeof(bytes);
    unsigned prepared = 0, completed = 0;
    IOReturn prepareResult = kIOReturnSuccess;
    size_t getLength() const { return length; }
    IOReturn prepare() { ++prepared; return prepareResult; }
    IOReturn complete() { ++completed; return kIOReturnSuccess; }
    IOByteCount readBytes(size_t offset, void *dst, size_t n) const
    {
        std::memcpy(dst, bytes + offset, n);
        return n;
    }
    IOByteCount writeBytes(size_t offset, const void *src, size_t n)
    {
        std::memcpy(bytes + offset, src, n);
        return n;
    }
};

struct IOExternalMethodArguments {
    const uint64_t *scalarInput = nullptr;
    uint32_t scalarInputCount = 0;
    uint64_t *scalarOutput = nullptr;
    uint32_t scalarOutputCount = 0;
    void *structureOutput = nullptr;
    uint32_t structureOutputSize = 0;
    IOMemoryDescriptor *structureOutputDescriptor = nullptr;
    uint32_t structureOutputDescriptorSize = 0;
    const void *structureInput = nullptr;
    uint32_t structureInputSize = 0;
    IOMemoryDescriptor *structureInputDescriptor = nullptr;
    uint32_t structureInputDescriptorSize = 0;
};

struct IOExternalMethodDispatch {};
class IOService;

class IOUserClient : public OSObject {
public:
    bool started = false, terminated = false;
    static IOReturn clientHasPrivilege(void *security, const char *privilege)
    {
        auto *task = static_cast<MockTask *>(security);
        if (task && task->admin && std::strcmp(privilege, kIOClientPrivilegeAdministrator) == 0)
            return kIOReturnSuccess;
        return kIOReturnNotPrivileged;
    }
    static OSObject *copyClientEntitlement(task_t task, const char *name)
    {
        if (task && task->entitlements.count(name))
            return kOSBooleanTrue;
        return nullptr;
    }
    virtual bool initWithTask(task_t, void *, UInt32, OSDictionary *) { return true; }
    bool attach(IOService *) { return true; }
    void detach(IOService *) {}
    virtual bool start(IOService *) { started = true; return true; }
    void terminate() { terminated = true; }
    virtual IOReturn clientClose() { return kIOReturnSuccess; }
    virtual IOReturn externalMethod(uint32_t, IOExternalMethodArguments *, IOExternalMethodDispatch * = nullptr,
                                    OSObject * = nullptr, void * = nullptr) = 0;
};

#define OSDeclareDefaultStructors(name)
#define OSDefineMetaClassAndStructors(name, base)

class IOService : public OSObject {
public:
    unsigned publications = 0, stops = 0;
    std::vector<std::pair<UInt32, int32_t>> messages;  // interest messages with a 4-byte argument
    virtual IOReturn messageClients(UInt32 type, void *argument = nullptr, size_t argSize = 0)
    {
        int32_t value = 0;
        if (argument && argSize == sizeof(value))
            std::memcpy(&value, argument, sizeof(value));
        messages.emplace_back(type, value);
        return kIOReturnSuccess;
    }
    virtual bool init(OSDictionary * = nullptr) { return true; }
    virtual bool start(IOService *) { return true; }
    virtual void stop(IOService *) { ++stops; }
    virtual void free() {}
    void setName(const char *) {}
    bool setProperty(const char *, bool) { return true; }
    void registerService() { ++publications; }
    virtual IOReturn newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) = 0;
    virtual IOReturn newUserClient(task_t, void *, UInt32, IOUserClient **) = 0;
};

constexpr size_t SHA256_DIGEST_LENGTH = 32;
struct SHA256_CTX {
    EVP_MD_CTX *md = nullptr;
};
inline void SHA256_Init(SHA256_CTX *ctx)
{
    ctx->md = EVP_MD_CTX_new();
    EVP_DigestInit_ex(ctx->md, EVP_sha256(), nullptr);
}
inline void SHA256_Update(SHA256_CTX *ctx, const void *data, size_t len)
{
    EVP_DigestUpdate(ctx->md, data, len);
}
inline void SHA256_Final(void *digest, SHA256_CTX *ctx)
{
    unsigned int outLen = 0;
    EVP_DigestFinal_ex(ctx->md, static_cast<unsigned char *>(digest), &outLen);
    EVP_MD_CTX_free(ctx->md);
    ctx->md = nullptr;
}

constexpr size_t SHA512_DIGEST_LENGTH = 64, SHA512_BLOCK_LENGTH = 128;
// Copyable, as libkern's is: the input is kept and hashed at Final.
struct SHA512_CTX {
    uint8_t data[2048];
    size_t len;
};
inline void SHA512_Init(SHA512_CTX *ctx) { ctx->len = 0; }
inline void SHA512_Update(SHA512_CTX *ctx, const void *data, size_t len)
{
    if (len > sizeof(ctx->data) - ctx->len)
        std::abort();
    std::memcpy(ctx->data + ctx->len, data, len);
    ctx->len += len;
}
inline void SHA512_Final(void *digest, SHA512_CTX *ctx)
{
    unsigned int outLen = 0;
    EVP_Digest(ctx->data, ctx->len, static_cast<unsigned char *>(digest), &outLen, EVP_sha512(), nullptr);
}

struct MockFile {
    std::vector<uint8_t> bytes;
    uint32_t uid = 0, mode = 0600;
    bool directory = false;
};
inline std::map<std::string, MockFile> gFiles;
inline size_t gReaddirMaxEntries = 1000;  // entries one VNOP_READDIR returns at most
inline uint32_t gSessionUid = 0;          // the audit session user of the calling task

using off_t = int64_t;
using caddr_t = char *;
using proc_t = void *;
using kauth_cred_t = void *;
using user_size_t = uint64_t;
struct vfs_context {
    bool kernel;
};
using vfs_context_t = vfs_context *;
struct vnode {
    std::string path;
};
using vnode_t = vnode *;
#define NULLVP nullptr
constexpr int FREAD = 1, VNODE_LOOKUP_NOFOLLOW = 1, UIO_READ = 0, UIO_SYSSPACE = 2, IO_NOAUTH = 0x8000;
#ifndef CAST_USER_ADDR_T
#define CAST_USER_ADDR_T(p) static_cast<user_addr_t>(reinterpret_cast<uintptr_t>(p))
#endif

inline vfs_context gKernelContext{true};
inline vfs_context_t vfs_context_kernel() { return &gKernelContext; }
inline vfs_context_t vfs_context_create(vfs_context_t) { return new vfs_context{false}; }
inline int vfs_context_rele(vfs_context_t ctx)
{
    delete ctx;
    return 0;
}
inline kauth_cred_t vfs_context_ucred(vfs_context_t) { return nullptr; }
inline proc_t vfs_context_proc(vfs_context_t) { return nullptr; }
inline bool gPlatformBinary = true;
inline int gCallingProcess;
inline proc_t current_proc() { return &gCallingProcess; }
inline int csproc_get_platform_binary(proc_t process) { return process == &gCallingProcess && gPlatformBinary; }
struct audit_token_t {
    unsigned int val[8];
};
inline int vfs_context_copy_audit_token(vfs_context_t, audit_token_t *token)
{
    *token = audit_token_t{};
    token->val[0] = gSessionUid;
    return 0;
}

// Files are read only in the kernel's context, which no task's sandbox or permissions limit.
inline int vnode_open(const char *path, int, int, int, vnode_t *vpp, vfs_context_t ctx)
{
    if (!ctx->kernel || !gFiles.count(path))
        return 2;
    *vpp = new vnode{path};
    return 0;
}
inline int vnode_close(vnode_t vp, int, vfs_context_t)
{
    delete vp;
    return 0;
}
inline bool vnode_isreg(vnode_t vp) { return !gFiles.at(vp->path).directory; }
inline bool vnode_isdir(vnode_t vp) { return gFiles.at(vp->path).directory; }
struct vnode_attr {
    uint32_t va_uid, va_mode;
    uint64_t va_data_size;
};
#define VATTR_INIT(va) (*(va) = vnode_attr{})
#define VATTR_WANTED(va, field) ((void)(va))
#define VATTR_IS_SUPPORTED(va, field) ((void)(va), true)
inline int vnode_getattr(vnode_t vp, vnode_attr *va, vfs_context_t)
{
    const MockFile &file = gFiles.at(vp->path);
    va->va_uid = file.uid;
    va->va_mode = file.mode;
    va->va_data_size = file.bytes.size();
    return 0;
}
inline int vn_rdwr(int, vnode_t vp, caddr_t base, int len, off_t offset, int, int, kauth_cred_t, int *resid, proc_t)
{
    const std::vector<uint8_t> &bytes = gFiles.at(vp->path).bytes;
    const size_t start = std::min(static_cast<size_t>(offset), bytes.size());
    const size_t n = std::min(static_cast<size_t>(len), bytes.size() - start);
    std::memcpy(base, bytes.data() + start, n);
    *resid = len - static_cast<int>(n);
    return 0;
}

struct uio {
    off_t offset;
    char *base;
    size_t resid;
};
using uio_t = uio *;
inline uio_t uio_create(int, off_t offset, int, int) { return new uio{offset, nullptr, 0}; }
inline int uio_addiov(uio_t u, user_addr_t base, user_size_t len)
{
    u->base = reinterpret_cast<char *>(static_cast<uintptr_t>(base));
    u->resid = len;
    return 0;
}
inline off_t uio_offset(uio_t u) { return u->offset; }
inline int64_t uio_resid(uio_t u) { return static_cast<int64_t>(u->resid); }
inline void uio_free(uio_t u) { delete u; }

// Darwin's struct dirent (32-bit inode).
struct dirent {
    uint32_t d_ino;
    uint16_t d_reclen;
    uint8_t d_type;
    uint8_t d_namlen;
    char d_name[256];
};
// The offset counts entries.
inline int VNOP_READDIR(vnode_t dir, uio_t u, int, int *eof, int *count, vfs_context_t)
{
    std::vector<std::string> names;
    const std::string prefix = dir->path + "/";
    for (const auto &[path, file] : gFiles) {
        if (path.compare(0, prefix.size(), prefix) == 0 && path.find('/', prefix.size()) == std::string::npos)
            names.push_back(path.substr(prefix.size()));
    }
    size_t index = static_cast<size_t>(u->offset), written = 0;
    *count = 0;
    while (index < names.size() && written < gReaddirMaxEntries) {
        const std::string &name = names[index];
        const size_t reclen = (offsetof(dirent, d_name) + name.size() + 1 + 3) & ~size_t(3);
        if (reclen > u->resid)
            break;
        dirent entry{};
        entry.d_reclen = static_cast<uint16_t>(reclen);
        entry.d_namlen = static_cast<uint8_t>(name.size());
        std::memcpy(entry.d_name, name.c_str(), name.size() + 1);
        std::memcpy(u->base, &entry, reclen);
        u->base += reclen;
        u->resid -= reclen;
        ++index;
        ++written;
        ++*count;
    }
    u->offset = static_cast<off_t>(index);
    *eof = index >= names.size();
    return 0;
}

// Host OpenSSL 3 implementation of the com.apple.kec.corecrypto ccec_* / ccecdh_* / ccrng ABI.
extern "C" {
struct ccec_cp {
    const char *group;
    size_t primeBytes;
};
struct ccrng_state {
    uint8_t dummy;
};
}  // extern "C"

namespace host_ccec {
inline const ccec_cp kCp256{"prime256v1", 32};
inline const ccec_cp kCp384{"secp384r1", 48};
inline ccrng_state gRng{1};

struct Ctx {
    const ccec_cp *cp;
    uint8_t pub[97];
    size_t pubLen;
    uint8_t priv[48];
    size_t privLen;
};

inline EVP_PKEY *makeKey(const ccec_cp *cp, const uint8_t *pub, size_t pubLen, const uint8_t *priv, size_t privLen)
{
    if (!cp || !pub || !pubLen)
        return nullptr;
    OSSL_PARAM_BLD *bld = OSSL_PARAM_BLD_new();
    BIGNUM *bn = priv ? BN_bin2bn(priv, static_cast<int>(privLen), nullptr) : nullptr;
    EVP_PKEY *pkey = nullptr;
    EVP_PKEY_CTX *ctx = nullptr;
    OSSL_PARAM *params = nullptr;
    if (bld && (!priv || bn) &&
        OSSL_PARAM_BLD_push_utf8_string(bld, OSSL_PKEY_PARAM_GROUP_NAME, cp->group, 0) &&
        OSSL_PARAM_BLD_push_octet_string(bld, OSSL_PKEY_PARAM_PUB_KEY, pub, pubLen) &&
        (!bn || OSSL_PARAM_BLD_push_BN(bld, OSSL_PKEY_PARAM_PRIV_KEY, bn))) {
        params = OSSL_PARAM_BLD_to_param(bld);
        ctx = EVP_PKEY_CTX_new_from_name(nullptr, "EC", nullptr);
        if (params && ctx && EVP_PKEY_fromdata_init(ctx) > 0) {
            if (EVP_PKEY_fromdata(ctx, &pkey, priv ? EVP_PKEY_KEYPAIR : EVP_PKEY_PUBLIC_KEY, params) <= 0) {
                EVP_PKEY_free(pkey);
                pkey = nullptr;
            }
        }
    }
    EVP_PKEY_CTX_free(ctx);
    OSSL_PARAM_free(params);
    BN_clear_free(bn);
    OSSL_PARAM_BLD_free(bld);
    return pkey;
}
}  // namespace host_ccec

extern "C" {
inline const struct ccec_cp *ccec_cp_256(void) { return &host_ccec::kCp256; }
inline const struct ccec_cp *ccec_cp_384(void) { return &host_ccec::kCp384; }
inline struct ccrng_state *ccrng(int *error)
{
    if (error)
        *error = 0;
    return &host_ccec::gRng;
}

inline int ccec_compact_generate_key(const struct ccec_cp *cp, struct ccrng_state *rng, void *key)
{
    if (!cp || !rng || !key)
        return -1;
    auto *ctx = static_cast<host_ccec::Ctx *>(key);
    for (int attempt = 0; attempt < 64; ++attempt) {
        EVP_PKEY *pkey = EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", cp->group);
        if (!pkey)
            return -1;
        uint8_t pub[133]{};
        size_t pubLen = 0;
        BIGNUM *bn = nullptr;
        const bool ok = EVP_PKEY_get_octet_string_param(pkey, OSSL_PKEY_PARAM_PUB_KEY, pub, sizeof(pub), &pubLen) == 1 &&
                        pubLen == 1 + 2 * cp->primeBytes && pub[0] == 0x04 &&
                        EVP_PKEY_get_bn_param(pkey, OSSL_PKEY_PARAM_PRIV_KEY, &bn) == 1 && bn;
        if (ok && (pub[pubLen - 1] & 1) == 0) {
            ctx->cp = cp;
            std::memcpy(ctx->pub, pub, pubLen);
            ctx->pubLen = pubLen;
            ctx->privLen = cp->primeBytes;
            const int n = BN_bn2binpad(bn, ctx->priv, static_cast<int>(cp->primeBytes));
            BN_clear_free(bn);
            EVP_PKEY_free(pkey);
            return n == static_cast<int>(cp->primeBytes) ? 0 : -1;
        }
        BN_clear_free(bn);
        EVP_PKEY_free(pkey);
    }
    return -1;
}

inline void ccec_x963_export(int fullkey, uint8_t *out, void *key)
{
    if (!out || !key)
        return;
    const auto *ctx = static_cast<const host_ccec::Ctx *>(key);
    if (!ctx->cp || ctx->pubLen != 1 + 2 * ctx->cp->primeBytes)
        return;
    std::memcpy(out, ctx->pub, ctx->pubLen);
    if (fullkey && ctx->privLen == ctx->cp->primeBytes)
        std::memcpy(out + ctx->pubLen, ctx->priv, ctx->privLen);
}

inline int ccec_x963_import_pub(const struct ccec_cp *cp, size_t in_len, const uint8_t *in, void *key)
{
    if (!cp || !in || !key)
        return -1;
    EVP_PKEY *pkey = host_ccec::makeKey(cp, in, in_len, nullptr, 0);
    if (!pkey)
        return -1;
    EVP_PKEY_CTX *chk = EVP_PKEY_CTX_new_from_pkey(nullptr, pkey, nullptr);
    auto *ctx = static_cast<host_ccec::Ctx *>(key);
    uint8_t pub[133]{};
    size_t pubLen = 0;
    const bool ok = chk && EVP_PKEY_public_check(chk) == 1 &&
                    EVP_PKEY_get_octet_string_param(pkey, OSSL_PKEY_PARAM_PUB_KEY, pub, sizeof(pub), &pubLen) == 1 &&
                    pubLen == 1 + 2 * cp->primeBytes;
    EVP_PKEY_CTX_free(chk);
    EVP_PKEY_free(pkey);
    if (!ok)
        return -1;
    ctx->cp = cp;
    std::memcpy(ctx->pub, pub, pubLen);
    ctx->pubLen = pubLen;
    ctx->privLen = 0;
    return 0;
}

inline int ccec_compact_import_pub(const struct ccec_cp *cp, size_t in_len, const uint8_t *in, void *key)
{
    if (!cp || !in || in_len != cp->primeBytes)
        return -1;
    uint8_t comp[49]{};
    comp[0] = 0x02;
    std::memcpy(comp + 1, in, in_len);
    return ccec_x963_import_pub(cp, 1 + in_len, comp, key);
}

inline int ccec_x963_import_priv(const struct ccec_cp *cp, size_t in_len, const uint8_t *in, void *key)
{
    if (!cp || !in || !key || in_len != 1 + 3 * cp->primeBytes || in[0] != 0x04)
        return -1;
    const size_t pubLen = 1 + 2 * cp->primeBytes;
    EVP_PKEY *pkey = host_ccec::makeKey(cp, in, pubLen, in + pubLen, cp->primeBytes);
    if (!pkey)
        return -1;
    EVP_PKEY_CTX *chk = EVP_PKEY_CTX_new_from_pkey(nullptr, pkey, nullptr);
    const bool ok = chk && EVP_PKEY_check(chk) == 1;
    EVP_PKEY_CTX_free(chk);
    EVP_PKEY_free(pkey);
    if (!ok)
        return -1;
    auto *ctx = static_cast<host_ccec::Ctx *>(key);
    ctx->cp = cp;
    std::memcpy(ctx->pub, in, pubLen);
    ctx->pubLen = pubLen;
    std::memcpy(ctx->priv, in + pubLen, cp->primeBytes);
    ctx->privLen = cp->primeBytes;
    return 0;
}

inline int ccec_sign(void *key, size_t digest_len, const uint8_t *digest,
                     size_t *sig_len, uint8_t *sig, struct ccrng_state *rng)
{
    if (!key || !digest || !sig_len || !sig || !rng)
        return -1;
    const auto *ctx = static_cast<const host_ccec::Ctx *>(key);
    EVP_PKEY *pkey = host_ccec::makeKey(ctx->cp, ctx->pub, ctx->pubLen, ctx->priv, ctx->privLen);
    if (!pkey)
        return -1;
    EVP_PKEY_CTX *pctx = EVP_PKEY_CTX_new_from_pkey(nullptr, pkey, nullptr);
    const bool ok = pctx && EVP_PKEY_sign_init(pctx) > 0 &&
                    EVP_PKEY_sign(pctx, sig, sig_len, digest, digest_len) > 0;
    EVP_PKEY_CTX_free(pctx);
    EVP_PKEY_free(pkey);
    return ok ? 0 : -1;
}

inline int ccecdh_compute_shared_secret(void *priv, void *pub, size_t *out_len, uint8_t *out, struct ccrng_state *rng)
{
    if (!priv || !pub || !out_len || !out || !rng)
        return -1;
    const auto *kPriv = static_cast<const host_ccec::Ctx *>(priv);
    const auto *kPub = static_cast<const host_ccec::Ctx *>(pub);
    if (!kPriv->cp || kPriv->cp != kPub->cp)
        return -1;
    EVP_PKEY *pPriv = host_ccec::makeKey(kPriv->cp, kPriv->pub, kPriv->pubLen, kPriv->priv, kPriv->privLen);
    EVP_PKEY *pPub = host_ccec::makeKey(kPub->cp, kPub->pub, kPub->pubLen, nullptr, 0);
    EVP_PKEY_CTX *pctx = pPriv ? EVP_PKEY_CTX_new_from_pkey(nullptr, pPriv, nullptr) : nullptr;
    const bool ok = pPriv && pPub && pctx && EVP_PKEY_derive_init(pctx) > 0 &&
                    EVP_PKEY_derive_set_peer(pctx, pPub) > 0 && EVP_PKEY_derive(pctx, out, out_len) > 0;
    EVP_PKEY_CTX_free(pctx);
    EVP_PKEY_free(pPriv);
    EVP_PKEY_free(pPub);
    return ok ? 0 : -1;
}

// Deterministic host test implementation of the com.apple.kec.corecrypto cckem_* ABI
// (Kyber-768/1024 and ML-KEM-768/1024 exact sizes matching 26C62 kernel corecrypto).
struct cckem_info {
    uint8_t id;
    size_t pubLen;
    size_t privLen;
    size_t encLen;
    size_t sharedLen;
};
struct cckem_pub_ctx {
    const struct cckem_info *info;
    uint8_t pub[1568];
    bool hasPub;
};
struct cckem_full_ctx {
    struct cckem_pub_ctx pubCtx;
    uint8_t priv[3168];
    bool hasPriv;
};
using cckem_full_ctx_t = struct cckem_full_ctx *;
using cckem_pub_ctx_t = struct cckem_pub_ctx *;

namespace host_cckem {
inline const cckem_info kKyber768{1, 1184, 2400, 1088, 32};
inline const cckem_info kKyber1024{2, 1568, 3168, 1568, 32};
inline const cckem_info kMlKem768{3, 1184, 2400, 1088, 32};
inline const cckem_info kMlKem1024{4, 1568, 3168, 1568, 32};

inline void deriveSecret(uint8_t id, const uint8_t *seed, size_t seedLen, const uint8_t *nonce, size_t nonceLen,
                         uint8_t out[32])
{
    SHA256_CTX ctx;
    SHA256_Init(&ctx);
    SHA256_Update(&ctx, &id, 1);
    SHA256_Update(&ctx, seed, seedLen);
    SHA256_Update(&ctx, nonce, nonceLen);
    SHA256_Final(out, &ctx);
}
}  // namespace host_cckem

inline const struct cckem_info *cckem_kyber768() { return &host_cckem::kKyber768; }
inline const struct cckem_info *cckem_kyber1024() { return &host_cckem::kKyber1024; }
inline const struct cckem_info *cckem_mlkem768() { return &host_cckem::kMlKem768; }
inline const struct cckem_info *cckem_mlkem1024() { return &host_cckem::kMlKem1024; }
inline size_t cckem_sizeof_full_ctx(const struct cckem_info *) { return sizeof(cckem_full_ctx); }
inline size_t cckem_sizeof_pub_ctx(const struct cckem_info *) { return sizeof(cckem_pub_ctx); }
inline void cckem_full_ctx_init(struct cckem_full_ctx *ctx, const struct cckem_info *info)
{
    std::memset(ctx, 0, sizeof(*ctx));
    ctx->pubCtx.info = info;
}
inline void cckem_pub_ctx_init(struct cckem_pub_ctx *ctx, const struct cckem_info *info)
{
    std::memset(ctx, 0, sizeof(*ctx));
    ctx->info = info;
}
inline struct cckem_pub_ctx *cckem_public_ctx(struct cckem_full_ctx *ctx) { return ctx ? &ctx->pubCtx : nullptr; }
inline size_t cckem_encapsulated_key_nbytes_info(const struct cckem_info *info) { return info ? info->encLen : 0; }
inline size_t cckem_shared_key_nbytes_info(const struct cckem_info *info) { return info ? info->sharedLen : 0; }
inline size_t cckem_pubkey_nbytes_info(const struct cckem_info *info) { return info ? info->pubLen : 0; }
inline size_t cckem_privkey_nbytes_info(const struct cckem_info *info) { return info ? info->privLen : 0; }
inline int cckem_generate_key(struct cckem_full_ctx *ctx, struct ccrng_state *)
{
    if (!ctx || !ctx->pubCtx.info)
        return -1;
    const auto *info = ctx->pubCtx.info;
    uint8_t seed[32];
    read_random(seed, sizeof(seed));
    std::memset(ctx->pubCtx.pub, 0, info->pubLen);
    std::memset(ctx->priv, 0, info->privLen);
    ctx->pubCtx.pub[0] = info->id;
    ctx->priv[0] = info->id;
    std::memcpy(ctx->pubCtx.pub + 1, seed, sizeof(seed));
    std::memcpy(ctx->priv + 1, seed, sizeof(seed));
    ctx->pubCtx.hasPub = true;
    ctx->hasPriv = true;
    return 0;
}
inline int cckem_export_pubkey(const struct cckem_pub_ctx *ctx, size_t *pubkey_nbytes, uint8_t *pubkey)
{
    if (!ctx || !ctx->info || !ctx->hasPub || !pubkey_nbytes || !pubkey || *pubkey_nbytes < ctx->info->pubLen)
        return -1;
    std::memcpy(pubkey, ctx->pub, ctx->info->pubLen);
    *pubkey_nbytes = ctx->info->pubLen;
    return 0;
}
inline int cckem_export_privkey(const struct cckem_full_ctx *ctx, size_t *privkey_nbytes, uint8_t *privkey)
{
    if (!ctx || !ctx->pubCtx.info || !ctx->hasPriv || !privkey_nbytes || !privkey ||
        *privkey_nbytes < ctx->pubCtx.info->privLen)
        return -1;
    std::memcpy(privkey, ctx->priv, ctx->pubCtx.info->privLen);
    *privkey_nbytes = ctx->pubCtx.info->privLen;
    return 0;
}
inline int cckem_import_pubkey(const struct cckem_info *info, size_t pubkey_nbytes, const uint8_t *pubkey,
                               struct cckem_pub_ctx *ctx)
{
    if (!info || !ctx || !pubkey || pubkey_nbytes != info->pubLen || pubkey[0] != info->id)
        return -1;
    ctx->info = info;
    std::memcpy(ctx->pub, pubkey, info->pubLen);
    ctx->hasPub = true;
    return 0;
}
inline int cckem_import_privkey(const struct cckem_info *info, size_t privkey_nbytes, const uint8_t *privkey,
                                struct cckem_full_ctx *ctx)
{
    if (!info || !ctx || !privkey || privkey_nbytes != info->privLen || privkey[0] != info->id)
        return -1;
    ctx->pubCtx.info = info;
    std::memcpy(ctx->priv, privkey, info->privLen);
    ctx->hasPriv = true;
    return 0;
}
inline int cckem_encapsulate(const struct cckem_pub_ctx *ctx, size_t ek_nbytes, uint8_t *ek, size_t sk_nbytes,
                             uint8_t *sk, struct ccrng_state *)
{
    if (!ctx || !ctx->info || !ctx->hasPub || !ek || !sk || ek_nbytes != ctx->info->encLen ||
        sk_nbytes != ctx->info->sharedLen)
        return -1;
    std::memset(ek, 0, ek_nbytes);
    ek[0] = ctx->info->id;
    read_random(ek + 1, 32);
    host_cckem::deriveSecret(ctx->info->id, ctx->pub + 1, 32, ek + 1, 32, sk);
    return 0;
}
inline int cckem_decapsulate(const struct cckem_full_ctx *ctx, size_t ek_nbytes, const uint8_t *ek, size_t sk_nbytes,
                             uint8_t *sk)
{
    if (!ctx || !ctx->pubCtx.info || !ctx->hasPriv || !ek || !sk || ek_nbytes != ctx->pubCtx.info->encLen ||
        sk_nbytes != ctx->pubCtx.info->sharedLen || ek[0] != ctx->pubCtx.info->id)
        return -1;
    host_cckem::deriveSecret(ctx->pubCtx.info->id, ctx->priv + 1, 32, ek + 1, 32, sk);
    return 0;
}
}  // extern "C"
