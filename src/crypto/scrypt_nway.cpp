// Copyright (c) 2026 The Dobbscoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// Multi-way scrypt for the built-in miner. See scrypt_nway.h: nothing that
// validates a block uses this file.
//
// Each lane is exactly scrypt_1024_1_1_256() of crypto/scrypt.cpp:
//
//   B = PBKDF2-HMAC-SHA256(P = header, S = header, c = 1, 128 bytes)
//   X = ROMix(B)                         (the salsa20/8 core, N = 1024, r = 1)
//   out = PBKDF2-HMAC-SHA256(P = header, S = X, c = 1, 32 bytes)
//
// The core runs in pooler's SIMD assembly (crypto/scrypt-x64.S) for three or
// six lanes at once. The PBKDF2 steps run per lane here, on the same OpenSSL
// SHA-256 the generic code uses; they are a few percent of the work. (pooler's
// multi-lane SHA-256, sha2.c and sha2-x64.S, is GPL and is not used.)

#include <crypto/scrypt_nway.h>

#include <crypto/scrypt.h>
#include <crypto/sha256.h>

#include <assert.h>
#include <stdint.h>
#include <string.h>


#if defined(__x86_64__) && !defined(__ILP32__) && defined(__GNUC__)
#define SCRYPT_NWAY_X86_64 1
#include <cpuid.h>

// crypto/scrypt-x64.S. X holds the lanes' 32-word states back to back, V is
// the scratchpad (128 * N bytes per lane).
extern "C" void scrypt_core_3way(uint32_t* X, uint32_t* V, int N);      // AVX if CPU+OS allow, else SSE2
extern "C" void scrypt_core_3way_sse2(uint32_t* X, uint32_t* V, int N); // always SSE2
extern "C" void scrypt_core_6way(uint32_t* X, uint32_t* V, int N);      // AVX2 only
#endif

#if defined(__aarch64__) && defined(__ARM_NEON)
// Apple Silicon and other 64-bit ARM: Advanced SIMD (NEON) is part of the
// AArch64 baseline, so it needs no runtime check.
#define SCRYPT_NWAY_NEON 1
#include <arm_neon.h>
#endif

namespace {

static const int SCRYPT_N = 1024;
static const size_t LANE_BYTES = 128 * SCRYPT_N; // V per lane
static const size_t SCRATCH_ALIGN = 128;

// ---------------------------------------------------------------------------
// CPU features
// ---------------------------------------------------------------------------
struct CpuFeatures {
    bool sse2 = false;
    bool avx = false;       // CPU has AVX, OS saves YMM state
    bool avx2 = false;      // and CPU has AVX2
    bool cpu_avx = false;   // CPUID bits alone, for the log
    bool cpu_avx2 = false;
    bool os_ymm = false;
};

CpuFeatures DetectCpu()
{
    CpuFeatures f;
#ifdef SCRYPT_NWAY_X86_64
    f.sse2 = true; // part of the x86_64 baseline
    unsigned int eax, ebx, ecx, edx;
    unsigned int max_leaf = __get_cpuid_max(0, nullptr);
    if (max_leaf >= 1) {
        __cpuid(1, eax, ebx, ecx, edx);
        const bool osxsave = (ecx >> 27) & 1;
        f.cpu_avx = (ecx >> 28) & 1;
        if (osxsave) {
            // XCR0 bits 1 (SSE) and 2 (AVX): the OS saves XMM and YMM state
            // across context switches. Without it AVX code corrupts registers.
            uint32_t xcr0_lo, xcr0_hi;
            __asm__ __volatile__("xgetbv" : "=a"(xcr0_lo), "=d"(xcr0_hi) : "c"(0));
            f.os_ymm = (xcr0_lo & 6) == 6;
        }
        if (max_leaf >= 7) {
            __cpuid_count(7, 0, eax, ebx, ecx, edx);
            f.cpu_avx2 = (ebx >> 5) & 1;
        }
        f.avx = f.cpu_avx && osxsave && f.os_ymm;
        f.avx2 = f.avx && f.cpu_avx2;
    }
#endif
    return f;
}

const CpuFeatures& Cpu()
{
    static const CpuFeatures features = DetectCpu(); // thread-safe init (C++11)
    return features;
}

#if defined(SCRYPT_NWAY_X86_64) || defined(SCRYPT_NWAY_NEON)
// ---------------------------------------------------------------------------
// PBKDF2-HMAC-SHA256 with c = 1, keyed by an 80-byte header
// ---------------------------------------------------------------------------
// Same computation as PBKDF2_SHA256(..., c = 1, ...) in crypto/scrypt.cpp. The
// keyed inner and outer states are computed once per lane and used for both
// PBKDF2 calls, since both take the header as the password.
struct HmacKey {
    CSHA256 ictx;
    CSHA256 octx;
};

void HmacKeyInit(HmacKey& key, const unsigned char* header80)
{
    // An 80-byte key is longer than the 64-byte block: the key is SHA256(K).
    unsigned char khash[32];
    CSHA256 ctx;
    ctx.Write(header80, 80);
    ctx.Finalize(khash);

    unsigned char pad[64];
    memset(pad, 0x36, 64);
    for (int i = 0; i < 32; i++)
        pad[i] ^= khash[i];
    key.ictx.Write(pad, 64);

    memset(pad, 0x5c, 64);
    for (int i = 0; i < 32; i++)
        pad[i] ^= khash[i];
    key.octx.Write(pad, 64);
}

void Pbkdf2Sha256C1(const HmacKey& key, const unsigned char* salt, size_t saltlen, unsigned char* out, size_t dklen)
{
    CSHA256 salted = key.ictx;
    salted.Write(salt, saltlen);
    for (size_t i = 0; i * 32 < dklen; i++) {
        const uint32_t n = (uint32_t)(i + 1);
        const unsigned char ivec[4] = {(unsigned char)(n >> 24), (unsigned char)(n >> 16), (unsigned char)(n >> 8), (unsigned char)n};
        unsigned char ihash[32], u[32];

        CSHA256 ictx = salted;
        ictx.Write(ivec, 4);
        ictx.Finalize(ihash);

        CSHA256 octx = key.octx;
        octx.Write(ihash, 32);
        octx.Finalize(u);

        const size_t clen = (dklen - i * 32 < 32) ? dklen - i * 32 : 32;
        memcpy(out + i * 32, u, clen);
    }
}

unsigned char* AlignScratch(unsigned char* scratchpad)
{
    return (unsigned char*)(((uintptr_t)scratchpad + SCRATCH_ALIGN - 1) & ~(uintptr_t)(SCRATCH_ALIGN - 1));
}

// X is scrypt's B read as little-endian 32-bit words. x86 and AArch64 are
// little-endian, so the PBKDF2 output bytes ARE the words: no conversion.
typedef void (*ScryptCoreFn)(uint32_t* X, uint32_t* V, int N);

template <int LANES>
void ScryptSimd(ScryptCoreFn core, const unsigned char* input, unsigned char* output, unsigned char* scratchpad)
{
    alignas(128) uint32_t X[LANES * 32];
    HmacKey keys[LANES];
    for (int l = 0; l < LANES; l++) {
        HmacKeyInit(keys[l], input + 80 * l);
        Pbkdf2Sha256C1(keys[l], input + 80 * l, 80, (unsigned char*)&X[32 * l], 128);
    }
    core(X, (uint32_t*)AlignScratch(scratchpad), SCRYPT_N);
    for (int l = 0; l < LANES; l++)
        Pbkdf2Sha256C1(keys[l], (const unsigned char*)&X[32 * l], 128, output + 32 * l, 32);
}
#endif

#ifdef SCRYPT_NWAY_NEON
// ---------------------------------------------------------------------------
// The scrypt core in NEON intrinsics, LANES independent hashes interleaved
// ---------------------------------------------------------------------------
// Written for this tree (MIT). Each lane is the same computation as
// scrypt_core() in crypto/scrypt.cpp: for r = 1 the 32-word state is two
// 16-word salsa20/8 blocks, BlockMix is xor_salsa8(A, B); xor_salsa8(B, A),
// and ROMix runs that N times filling V, then N times reading V back.
//
// One salsa20/8 block lives in four vectors in the "diagonal" order Colin
// Percival's SSE2 scrypt uses: vector v holds words 5*(4v+i) mod 16, so the
// column and row quarter-rounds are plain vector operations and the matrix
// transposes in between are lane rotations (vextq). The order is applied when
// the state is loaded and undone when it is stored; V keeps it, since V is
// only ever read back by this code. Integerify reads word 0 of block B,
// which the diagonal order leaves in place.
//
// Lanes are independent: interleaving them gives the out-of-order core
// several dependency chains to run at once, which a single salsa20/8 chain
// cannot (every step needs the one before).

template <int K>
inline uint32x4_t Rotl(uint32x4_t v)
{
    return vsriq_n_u32(vshlq_n_u32(v, K), v, 32 - K);
}

// B ^= Bx; B = B + salsa20/8(B), for every lane.
template <int LANES>
inline void XorSalsa8(uint32x4_t (&B)[LANES][4], const uint32x4_t (&Bx)[LANES][4])
{
    uint32x4_t X0[LANES], X1[LANES], X2[LANES], X3[LANES];
    for (int l = 0; l < LANES; l++) {
        B[l][0] = veorq_u32(B[l][0], Bx[l][0]);
        B[l][1] = veorq_u32(B[l][1], Bx[l][1]);
        B[l][2] = veorq_u32(B[l][2], Bx[l][2]);
        B[l][3] = veorq_u32(B[l][3], Bx[l][3]);
        X0[l] = B[l][0];
        X1[l] = B[l][1];
        X2[l] = B[l][2];
        X3[l] = B[l][3];
    }
    for (int i = 0; i < 8; i += 2) {
        // Columns.
        for (int l = 0; l < LANES; l++) X1[l] = veorq_u32(X1[l], Rotl<7>(vaddq_u32(X0[l], X3[l])));
        for (int l = 0; l < LANES; l++) X2[l] = veorq_u32(X2[l], Rotl<9>(vaddq_u32(X1[l], X0[l])));
        for (int l = 0; l < LANES; l++) X3[l] = veorq_u32(X3[l], Rotl<13>(vaddq_u32(X2[l], X1[l])));
        for (int l = 0; l < LANES; l++) X0[l] = veorq_u32(X0[l], Rotl<18>(vaddq_u32(X3[l], X2[l])));
        for (int l = 0; l < LANES; l++) {
            X1[l] = vextq_u32(X1[l], X1[l], 3);
            X2[l] = vextq_u32(X2[l], X2[l], 2);
            X3[l] = vextq_u32(X3[l], X3[l], 1);
        }
        // Rows.
        for (int l = 0; l < LANES; l++) X3[l] = veorq_u32(X3[l], Rotl<7>(vaddq_u32(X0[l], X1[l])));
        for (int l = 0; l < LANES; l++) X2[l] = veorq_u32(X2[l], Rotl<9>(vaddq_u32(X3[l], X0[l])));
        for (int l = 0; l < LANES; l++) X1[l] = veorq_u32(X1[l], Rotl<13>(vaddq_u32(X2[l], X3[l])));
        for (int l = 0; l < LANES; l++) X0[l] = veorq_u32(X0[l], Rotl<18>(vaddq_u32(X1[l], X2[l])));
        for (int l = 0; l < LANES; l++) {
            X1[l] = vextq_u32(X1[l], X1[l], 1);
            X2[l] = vextq_u32(X2[l], X2[l], 2);
            X3[l] = vextq_u32(X3[l], X3[l], 3);
        }
    }
    for (int l = 0; l < LANES; l++) {
        B[l][0] = vaddq_u32(B[l][0], X0[l]);
        B[l][1] = vaddq_u32(B[l][1], X1[l]);
        B[l][2] = vaddq_u32(B[l][2], X2[l]);
        B[l][3] = vaddq_u32(B[l][3], X3[l]);
    }
}

// Load one 16-word block into the diagonal order.
inline void LoadDiag(const uint32_t* w, uint32x4_t (&v)[4])
{
    alignas(16) uint32_t t[16];
    for (int i = 0; i < 16; i++) t[i] = w[(5 * i) % 16];
    for (int k = 0; k < 4; k++) v[k] = vld1q_u32(t + 4 * k);
}

// And back.
inline void StoreDiag(uint32_t* w, const uint32x4_t (&v)[4])
{
    alignas(16) uint32_t t[16];
    for (int k = 0; k < 4; k++) vst1q_u32(t + 4 * k, v[k]);
    for (int i = 0; i < 16; i++) w[(5 * i) % 16] = t[i];
}

// X: LANES 32-word states back to back. V: 32 * N words per lane, back to back.
template <int LANES>
void ScryptCoreNeon(uint32_t* X, uint32_t* V, int N)
{
    uint32x4_t A[LANES][4], B[LANES][4];
    for (int l = 0; l < LANES; l++) {
        LoadDiag(X + 32 * l, A[l]);
        LoadDiag(X + 32 * l + 16, B[l]);
    }
    for (int i = 0; i < N; i++) {
        for (int l = 0; l < LANES; l++) {
            uint32_t* p = V + (size_t)32 * N * l + (size_t)32 * i;
            for (int k = 0; k < 4; k++) {
                vst1q_u32(p + 4 * k, A[l][k]);
                vst1q_u32(p + 16 + 4 * k, B[l][k]);
            }
        }
        XorSalsa8<LANES>(A, B);
        XorSalsa8<LANES>(B, A);
    }
    for (int i = 0; i < N; i++) {
        for (int l = 0; l < LANES; l++) {
            const uint32_t j = vgetq_lane_u32(B[l][0], 0) & (uint32_t)(N - 1);
            const uint32_t* p = V + (size_t)32 * N * l + (size_t)32 * j;
            for (int k = 0; k < 4; k++) {
                A[l][k] = veorq_u32(A[l][k], vld1q_u32(p + 4 * k));
                B[l][k] = veorq_u32(B[l][k], vld1q_u32(p + 16 + 4 * k));
            }
        }
        XorSalsa8<LANES>(A, B);
        XorSalsa8<LANES>(B, A);
    }
    for (int l = 0; l < LANES; l++) {
        StoreDiag(X + 32 * l, A[l]);
        StoreDiag(X + 32 * l + 16, B[l]);
    }
}

// Lanes interleaved by the NEON implementation. Picked by measurement on
// Apple Silicon (see contrib/scrypt-neon-bench); must stay <= SCRYPT_NWAY_MAX_LANES.
static const int NEON_LANES = 4;
static_assert(NEON_LANES <= SCRYPT_NWAY_MAX_LANES, "NEON lanes exceed the miner's buffers");

void ScryptCoreNeonDefault(uint32_t* X, uint32_t* V, int N)
{
    ScryptCoreNeon<NEON_LANES>(X, V, N);
}
#endif // SCRYPT_NWAY_NEON

} // namespace

const char* ScryptImplName(ScryptImpl impl)
{
    switch (impl) {
    case ScryptImpl::GENERIC: return "generic";
    case ScryptImpl::SSE2: return "sse2";
    case ScryptImpl::AVX: return "avx";
    case ScryptImpl::AVX2: return "avx2";
    case ScryptImpl::NEON: return "neon";
    }
    return "unknown";
}

std::string ScryptImplDescription(ScryptImpl impl)
{
    const char* label = "generic";
    switch (impl) {
    case ScryptImpl::GENERIC: label = "generic"; break;
    case ScryptImpl::SSE2: label = "SSE2"; break;
    case ScryptImpl::AVX: label = "AVX"; break;
    case ScryptImpl::AVX2: label = "AVX2"; break;
    case ScryptImpl::NEON: label = "NEON"; break;
    }
    return std::string(label) + " (" + std::to_string(ScryptImplLanes(impl)) + "-way)";
}

bool ScryptImplFromName(const std::string& name, ScryptImpl& impl)
{
    for (int i = 0; i < SCRYPT_IMPL_COUNT; i++) {
        if (name == ScryptImplName((ScryptImpl)i)) {
            impl = (ScryptImpl)i;
            return true;
        }
    }
    return false;
}

int ScryptImplLanes(ScryptImpl impl)
{
    switch (impl) {
    case ScryptImpl::GENERIC: return 1;
    case ScryptImpl::SSE2: return 3;
    case ScryptImpl::AVX: return 3;
    case ScryptImpl::AVX2: return 6;
    case ScryptImpl::NEON:
#ifdef SCRYPT_NWAY_NEON
        return NEON_LANES;
#else
        return 4;
#endif
    }
    return 1;
}

bool ScryptImplSupported(ScryptImpl impl)
{
    switch (impl) {
    case ScryptImpl::GENERIC: return true;
    case ScryptImpl::SSE2: return Cpu().sse2;
    case ScryptImpl::AVX: return Cpu().avx;
    case ScryptImpl::AVX2: return Cpu().avx2;
    case ScryptImpl::NEON:
#ifdef SCRYPT_NWAY_NEON
        return true;
#else
        return false;
#endif
    }
    return false;
}

ScryptImpl ScryptImplBest()
{
    if (ScryptImplSupported(ScryptImpl::NEON)) return ScryptImpl::NEON;
    if (ScryptImplSupported(ScryptImpl::AVX2)) return ScryptImpl::AVX2;
    if (ScryptImplSupported(ScryptImpl::AVX)) return ScryptImpl::AVX;
    if (ScryptImplSupported(ScryptImpl::SSE2)) return ScryptImpl::SSE2;
    return ScryptImpl::GENERIC;
}

std::string ScryptCpuFeatures()
{
#ifdef SCRYPT_NWAY_X86_64
    const CpuFeatures& f = Cpu();
    std::string s = "x86_64 sse2";
    if (f.cpu_avx) s += " avx";
    if (f.cpu_avx2) s += " avx2";
    s += f.os_ymm ? " (OS saves YMM)" : " (OS does not save YMM)";
    return s;
#elif defined(SCRYPT_NWAY_NEON)
    return "aarch64 neon";
#else
    return "no SIMD scrypt in this build";
#endif
}

size_t ScryptNwayScratchpadSize(ScryptImpl impl)
{
    return LANE_BYTES * ScryptImplLanes(impl) + SCRATCH_ALIGN - 1;
}

void scrypt_1024_1_1_256_nway(ScryptImpl impl, const unsigned char* input, unsigned char* output, unsigned char* scratchpad)
{
    assert(ScryptImplSupported(impl));
    switch (impl) {
#ifdef SCRYPT_NWAY_X86_64
    case ScryptImpl::SSE2:
        ScryptSimd<3>(scrypt_core_3way_sse2, input, output, scratchpad);
        return;
    case ScryptImpl::AVX:
        // scrypt_core_3way picks its AVX code itself when CPU and OS allow it,
        // which ScryptImplSupported(AVX) has just checked the same way.
        ScryptSimd<3>(scrypt_core_3way, input, output, scratchpad);
        return;
    case ScryptImpl::AVX2:
        ScryptSimd<6>(scrypt_core_6way, input, output, scratchpad);
        return;
#endif
#ifdef SCRYPT_NWAY_NEON
    case ScryptImpl::NEON:
        ScryptSimd<NEON_LANES>(ScryptCoreNeonDefault, input, output, scratchpad);
        return;
#endif
    default:
        // The generic code aligns its own 64-byte window in the scratchpad.
        scrypt_1024_1_1_256_sp((const char*)input, (char*)output, (char*)scratchpad);
        return;
    }
}
