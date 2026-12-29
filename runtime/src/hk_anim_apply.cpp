// HaruKaze Route-A Boot/Shutdown Animation & Wallpaper Safety Manager
// Integrated into zero-Qt `bin/hkd` multi-call binary (--anim-apply / --anim-restore /
// --shutdown-apply / --shutdown-restore / --wallpaper-apply / --wallpaper-restore).
//
// Five-gate MTD safety for `anm_logo`:
//   1. Park gate: /tmp/hk-vehicle.shm online, gear == 0 (P), speed_kmh < 0.1
//   2. Dynamic /proc/mtd lookup, hardcoded single whitelist "anm_logo", MEMGETINFO MTD_WRITEABLE
//   3. Strict MKV + H.264 SPS validation (1024x600, profile<=100, level<=32, SAR 1:1, 60fps, no audio, <=56272B)
//   4. First-time automatic factory backup to <root>/backup/anm_logo.orig + .sha256
//   5. Bad-block skipping MEMERASE + page-aligned write + full readback SHA-256 verification + auto-rollback

#include "hk_anim_apply.hpp"
#include "hk_telemetry.h"
#include "tweetnacl_ed25519.h"

#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <errno.h>
#include <fcntl.h>
#include <string>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <vector>

#ifdef __linux__
#include <sys/mount.h>
#include <mtd/mtd-user.h>
#ifndef MNT_DETACH
#define MNT_DETACH 2
#endif
#endif

namespace hk_anim {
namespace {

static const size_t kPartHdrSize    = 48u;
static const size_t kAnmLogoDlen    = 56320u; // 0xDC00 on both AE5i (1.01.15) & AE7 (1.00.61)
static const size_t kBootMkvMaxSize = kAnmLogoDlen - kPartHdrSize; // 56,272 B
static const char  *kDefaultRoot    = "/media/flash/userdata/harukaze";
static const char  *kShutdownTarget = "/usr/local/share/shutdown.h264";
static const char  *kUserWallDir    = "/media/flash/userdata/wallpaper";

static void setErr(char *buf, size_t cap, const char *msg)
{
    if (buf && cap > 0) std::snprintf(buf, cap, "%s", msg ? msg : "error");
}

static bool readAllFile(const char *path, std::vector<uint8_t> &out, size_t maxBytes)
{
    const int fd = ::open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return false;
    struct stat st;
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        static_cast<size_t>(st.st_size) > maxBytes) {
        ::close(fd);
        return false;
    }
    out.resize(static_cast<size_t>(st.st_size));
    size_t got = 0;
    while (got < out.size()) {
        const ssize_t r = ::read(fd, out.data() + got, out.size() - got);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) continue;
            ::close(fd);
            return false;
        }
        got += static_cast<size_t>(r);
    }
    ::close(fd);
    return true;
}

static bool writeAtomicFile(const std::string &dst, const uint8_t *data, size_t len, mode_t mode)
{
    std::string dir = dst;
    size_t slash = dir.find_last_of('/');
    if (slash != std::string::npos) {
        dir = dir.substr(0, slash);
        ::mkdir(dir.c_str(), 0755);
    }
    std::string tmp = dir + "/.ha.tmp";
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if (fd < 0) return false;
    size_t off = 0;
    bool ok = true;
    while (off < len) {
        const ssize_t w = ::write(fd, data + off, len - off);
        if (w <= 0) { if (w < 0 && errno == EINTR) continue; ok = false; break; }
        off += static_cast<size_t>(w);
    }
    ::close(fd);
    if (!ok) { ::unlink(tmp.c_str()); return false; }
    ::chmod(tmp.c_str(), mode);
    if (::rename(tmp.c_str(), dst.c_str()) != 0) { ::unlink(tmp.c_str()); return false; }
    return true;
}

static void sha256Hex(const uint8_t *data, size_t len, char outHex[65])
{
    uint8_t digest[32];
    hk_sha256_ctx ctx;
    hk_sha256_init(&ctx);
    hk_sha256_update(&ctx, data, len);
    hk_sha256_final(&ctx, digest);
    static const char *hx = "0123456789abcdef";
    for (int i = 0; i < 32; ++i) {
        outHex[i * 2]     = hx[digest[i] >> 4];
        outHex[i * 2 + 1] = hx[digest[i] & 15];
    }
    outHex[64] = '\0';
}

// ============================================================================
// H.264 Bitstream / RBSP / SPS / Slice Parser
// ============================================================================
struct BitReader {
    const uint8_t *buf;
    size_t len;
    size_t bitPos;

    bool readBit(uint32_t &out) {
        if (bitPos >= len * 8u) return false;
        out = (buf[bitPos >> 3] >> (7u - (bitPos & 7u))) & 1u;
        ++bitPos;
        return true;
    }
    bool readBits(int n, uint32_t &out) {
        out = 0;
        for (int i = 0; i < n; ++i) {
            uint32_t b = 0;
            if (!readBit(b)) return false;
            out = (out << 1) | b;
        }
        return true;
    }
    bool readUE(uint32_t &out) {
        int zeros = 0;
        uint32_t b = 0;
        while (true) {
            if (!readBit(b)) return false;
            if (b == 1u) break;
            if (++zeros > 30) return false;
        }
        uint32_t rem = 0;
        if (zeros > 0 && !readBits(zeros, rem)) return false;
        out = ((1u << zeros) - 1u) + rem;
        return true;
    }
    bool readSE(int32_t &out) {
        uint32_t u = 0;
        if (!readUE(u)) return false;
        out = (u & 1u) ? static_cast<int32_t>((u + 1u) >> 1) : -static_cast<int32_t>(u >> 1);
        return true;
    }
};

static std::vector<uint8_t> nalToRbsp(const uint8_t *nal, size_t len)
{
    std::vector<uint8_t> out;
    out.reserve(len);
    for (size_t i = 0; i < len; ++i) {
        if (i >= 2 && nal[i] == 0x03 && nal[i - 1] == 0x00 && nal[i - 2] == 0x00) continue;
        out.push_back(nal[i]);
    }
    return out;
}

struct SpsInfo {
    uint32_t profile_idc = 0;
    uint32_t level_idc   = 0;
    uint32_t width       = 0;
    uint32_t height      = 0;
    uint32_t sar_w       = 1;
    uint32_t sar_h       = 1;
};

static bool parseSpsNal(const uint8_t *nal, size_t len, SpsInfo &info)
{
    if (!nal || len < 4 || (nal[0] & 0x1Fu) != 7u) return false;
    std::vector<uint8_t> rbsp = nalToRbsp(nal + 1, len - 1);
    BitReader br{ rbsp.data(), rbsp.size(), 0 };
    uint32_t tmp = 0;
    if (!br.readBits(8, info.profile_idc)) return false;
    if (!br.readBits(8, tmp)) return false; // constraint flags
    if (!br.readBits(8, info.level_idc)) return false;
    if (!br.readUE(tmp)) return false; // sps_id

    uint32_t chromaFmt = 1;
    if (info.profile_idc == 100 || info.profile_idc == 110 || info.profile_idc == 122 ||
        info.profile_idc == 244 || info.profile_idc == 44 || info.profile_idc == 83 ||
        info.profile_idc == 86 || info.profile_idc == 118 || info.profile_idc == 128) {
        if (!br.readUE(chromaFmt)) return false;
        if (chromaFmt == 3) { if (!br.readBit(tmp)) return false; }
        if (!br.readUE(tmp)) return false; // bit_depth_luma
        if (!br.readUE(tmp)) return false; // bit_depth_chroma
        if (!br.readBit(tmp)) return false; // qpprime
        uint32_t seqScaling = 0;
        if (!br.readBit(seqScaling)) return false;
        if (seqScaling) {
            const int cnt = (chromaFmt != 3) ? 8 : 12;
            for (int i = 0; i < cnt; ++i) {
                uint32_t present = 0;
                if (!br.readBit(present)) return false;
                if (present) {
                    const int sz = (i < 6) ? 16 : 64;
                    int last = 8, next = 8;
                    for (int j = 0; j < sz; ++j) {
                        if (next != 0) {
                            int32_t ds = 0;
                            if (!br.readSE(ds)) return false;
                            next = (last + ds + 256) % 256;
                        }
                        last = (next == 0) ? last : next;
                    }
                }
            }
        }
    }
    if (!br.readUE(tmp)) return false; // log2_max_frame_num
    uint32_t pocType = 0;
    if (!br.readUE(pocType)) return false;
    if (pocType == 0) { if (!br.readUE(tmp)) return false; }
    else if (pocType == 1) {
        if (!br.readBit(tmp)) return false;
        int32_t se = 0;
        if (!br.readSE(se) || !br.readSE(se)) return false;
        uint32_t nref = 0;
        if (!br.readUE(nref)) return false;
        for (uint32_t i = 0; i < nref; ++i) { if (!br.readSE(se)) return false; }
    }
    if (!br.readUE(tmp)) return false; // max_num_ref_frames
    if (!br.readBit(tmp)) return false; // gaps
    uint32_t picW = 0, picH = 0, frameMbsOnly = 0;
    if (!br.readUE(picW) || !br.readUE(picH) || !br.readBit(frameMbsOnly)) return false;
    if (!frameMbsOnly) { if (!br.readBit(tmp)) return false; }
    if (!br.readBit(tmp)) return false; // direct_8x8
    uint32_t crop = 0, cl = 0, cr = 0, ct = 0, cb = 0;
    if (!br.readBit(crop)) return false;
    if (crop) {
        if (!br.readUE(cl) || !br.readUE(cr) || !br.readUE(ct) || !br.readUE(cb)) return false;
    }
    const uint32_t cropUnitX = (chromaFmt == 0) ? 1u : 2u;
    const uint32_t cropUnitY = (chromaFmt == 0 ? 1u : 2u) * (2u - frameMbsOnly);
    info.width  = (picW + 1u) * 16u - (cl + cr) * cropUnitX;
    info.height = (2u - frameMbsOnly) * (picH + 1u) * 16u - (ct + cb) * cropUnitY;

    uint32_t vui = 0;
    if (br.readBit(vui) && vui) {
        uint32_t aspect = 0;
        if (br.readBit(aspect) && aspect) {
            uint32_t idc = 0;
            if (br.readBits(8, idc)) {
                if (idc == 1) { info.sar_w = 1; info.sar_h = 1; }
                else if (idc == 255) {
                    br.readBits(16, info.sar_w);
                    br.readBits(16, info.sar_h);
                } else if (idc != 0) {
                    info.sar_w = idc; info.sar_h = 1; // non-1:1
                }
            }
        }
    }
    return true;
}

// ============================================================================
// Matroska EBML Header & Track Inspector for boot.mkv
// ============================================================================
static bool readVint(const uint8_t *buf, size_t len, size_t &pos, uint64_t &val, bool maskFirst)
{
    if (pos >= len) return false;
    uint8_t first = buf[pos];
    if (first == 0) return false;
    int width = 1;
    uint8_t mask = 0x80u;
    while (width <= 8 && (first & mask) == 0) { ++width; mask >>= 1; }
    if (width > 8 || pos + static_cast<size_t>(width) > len) return false;
    uint64_t v = maskFirst ? (first & (mask - 1u)) : first;
    for (int i = 1; i < width; ++i) v = (v << 8) | buf[pos + i];
    pos += static_cast<size_t>(width);
    val = v;
    return true;
}

static bool validateBootMkvBytes(const std::vector<uint8_t> &buf, char *errBuf, size_t errCap)
{
    if (buf.size() < 64 || buf.size() > kBootMkvMaxSize) {
        setErr(errBuf, errCap, "E_MKV_SIZE: boot.mkv exceeds 56272 B limit or too small");
        return false;
    }
    if (buf[0] != 0x1Au || buf[1] != 0x45u || buf[2] != 0xDFu || buf[3] != 0xA3u) {
        setErr(errBuf, errCap, "E_MKV_MAGIC: missing Matroska EBML header");
        return false;
    }

    // Walk top-level + Segment -> Tracks -> TrackEntry to verify codec, resolution, fps, no audio, SPS
    bool hasVideoAvc = false;
    bool hasAudio = false;
    uint64_t pixelW = 0, pixelH = 0, defDurNs = 0;
    std::vector<uint8_t> avcc;

    // Recursive minimal scanner over EBML master elements Segment(0x18538067), Tracks(0x1654AE6B),
    // TrackEntry(0xAE), Video(0xE0)
    struct Frame { size_t pos; size_t end; };
    std::vector<Frame> stack;
    stack.push_back({ 0, buf.size() });
    while (!stack.empty()) {
        Frame f = stack.back();
        stack.pop_back();
        size_t pos = f.pos;
        while (pos < f.end) {
            uint64_t id = 0, sz = 0;
            if (!readVint(buf.data(), f.end, pos, id, false)) break;
            if (!readVint(buf.data(), f.end, pos, sz, true)) break;
            const size_t elemEnd = (sz > f.end - pos) ? f.end : (pos + static_cast<size_t>(sz));
            if (id == 0x18538067ULL || id == 0x1654AE6BULL || id == 0xAEULL || id == 0xE0ULL) {
                stack.push_back({ pos, elemEnd });
            } else if (id == 0x83ULL && elemEnd > pos && elemEnd - pos <= 8) { // TrackType
                uint64_t tt = 0;
                for (size_t k = pos; k < elemEnd; ++k) tt = (tt << 8) | buf[k];
                if (tt == 2ULL) hasAudio = true;
            } else if (id == 0x86ULL) { // CodecID
                if (elemEnd - pos == 15 && std::memcmp(buf.data() + pos, "V_MPEG4/ISO/AVC", 15) == 0) {
                    hasVideoAvc = true;
                }
            } else if (id == 0xB0ULL && elemEnd - pos <= 8) { // PixelWidth
                pixelW = 0;
                for (size_t k = pos; k < elemEnd; ++k) pixelW = (pixelW << 8) | buf[k];
            } else if (id == 0xBAULL && elemEnd - pos <= 8) { // PixelHeight
                pixelH = 0;
                for (size_t k = pos; k < elemEnd; ++k) pixelH = (pixelH << 8) | buf[k];
            } else if (id == 0x23E383ULL && elemEnd - pos <= 8) { // DefaultDuration (ns)
                defDurNs = 0;
                for (size_t k = pos; k < elemEnd; ++k) defDurNs = (defDurNs << 8) | buf[k];
            } else if (id == 0x63A2ULL && elemEnd > pos) { // CodecPrivate (AVCC)
                avcc.assign(buf.data() + pos, buf.data() + elemEnd);
            }
            pos = elemEnd;
        }
    }

    if (hasAudio) { setErr(errBuf, errCap, "E_MKV_AUDIO: boot.mkv must not contain audio tracks"); return false; }
    if (!hasVideoAvc) { setErr(errBuf, errCap, "E_MKV_CODEC: missing V_MPEG4/ISO/AVC video track"); return false; }
    if (pixelW != 1024 || pixelH != 600) { setErr(errBuf, errCap, "E_MKV_DIM: resolution must be 1024x600"); return false; }
    if (defDurNs != 0 && (defDurNs < 16000000ULL || defDurNs > 17500000ULL)) {
        setErr(errBuf, errCap, "E_MKV_FPS: boot.mkv must be 60 fps");
        return false;
    }
    // Parse AVCC to validate SPS profile <= High(100), level <= 3.2(32), SAR 1:1
    if (avcc.size() < 9 || avcc[0] != 1u) {
        setErr(errBuf, errCap, "E_MKV_AVCC: missing AVCC CodecPrivate");
        return false;
    }
    const uint8_t numSps = avcc[5] & 0x1Fu;
    if (numSps < 1) { setErr(errBuf, errCap, "E_MKV_SPS: no SPS in AVCC"); return false; }
    const uint16_t spsLen = static_cast<uint16_t>((avcc[6] << 8) | avcc[7]);
    if (8u + spsLen > avcc.size()) { setErr(errBuf, errCap, "E_MKV_SPS: truncated SPS"); return false; }
    SpsInfo sps;
    if (!parseSpsNal(avcc.data() + 8, spsLen, sps)) {
        setErr(errBuf, errCap, "E_MKV_SPS: failed to parse H.264 SPS");
        return false;
    }
    if (sps.profile_idc > 100u) { setErr(errBuf, errCap, "E_MKV_PROFILE: H.264 profile > High(100)"); return false; }
    if (sps.level_idc > 32u) { setErr(errBuf, errCap, "E_MKV_LEVEL: H.264 level > 3.2 (causes SoC black screen)"); return false; }
    if (sps.width != 1024u || sps.height != 600u) { setErr(errBuf, errCap, "E_MKV_SPS_DIM: SPS dimension != 1024x600"); return false; }
    if (sps.sar_w != sps.sar_h) { setErr(errBuf, errCap, "E_MKV_SAR: SAR must be 1:1"); return false; }
    return true;
}

static bool validateShutdownH264Bytes(const std::vector<uint8_t> &buf, char *errBuf, size_t errCap)
{
    if (buf.size() < 32) { setErr(errBuf, errCap, "E_H264: file too small"); return false; }
    // Collect Annex-B NAL unit spans
    std::vector<std::pair<size_t, size_t>> nals;
    size_t i = 0;
    while (i + 3 < buf.size()) {
        size_t scLen = 0;
        if (buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 1) scLen = 3;
        else if (i + 4 < buf.size() && buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 0 && buf[i + 3] == 1) scLen = 4;
        if (scLen == 0) { ++i; continue; }
        const size_t start = i + scLen;
        size_t j = start;
        while (j + 3 < buf.size()) {
            if (buf[j] == 0 && buf[j + 1] == 0 && (buf[j + 2] == 1 || (buf[j + 2] == 0 && buf[j + 3] == 1))) break;
            ++j;
        }
        if (j + 3 >= buf.size()) j = buf.size();
        if (j > start) nals.push_back({ start, j - start });
        i = j;
    }
    if (nals.empty()) { setErr(errBuf, errCap, "E_H264: no Annex-B NAL units"); return false; }

    bool haveSps = false;
    int iFrames = 0, bFrames = 0, slices = 0;
    for (size_t k = 0; k < nals.size(); ++k) {
        const uint8_t *nal = buf.data() + nals[k].first;
        const size_t nlen  = nals[k].second;
        const uint8_t ntype = nal[0] & 0x1Fu;
        if (ntype == 7u) {
            SpsInfo sps;
            if (!parseSpsNal(nal, nlen, sps)) { setErr(errBuf, errCap, "E_H264_SPS: parse error"); return false; }
            if (sps.width != 1024u || sps.height != 600u) { setErr(errBuf, errCap, "E_H264_DIM: must be 1024x600"); return false; }
            if (sps.profile_idc > 100u || sps.level_idc > 32u) { setErr(errBuf, errCap, "E_H264_PROF: exceeds High@3.2"); return false; }
            haveSps = true;
        } else if (ntype == 1u || ntype == 5u) {
            std::vector<uint8_t> rbsp = nalToRbsp(nal + 1, std::min<size_t>(nlen - 1, 16));
            BitReader br{ rbsp.data(), rbsp.size(), 0 };
            uint32_t firstMb = 0, sliceType = 0;
            if (br.readUE(firstMb) && br.readUE(sliceType)) {
                ++slices;
                const uint32_t st = sliceType % 5u;
                if (st == 1u) ++bFrames;
                if (st == 2u || ntype == 5u) ++iFrames;
            }
        }
    }
    if (!haveSps) { setErr(errBuf, errCap, "E_H264_SPS: missing SPS"); return false; }
    if (slices == 0 || iFrames == 0) { setErr(errBuf, errCap, "E_H264_SLICE: no video slices"); return false; }
    if (bFrames > 0) { setErr(errBuf, errCap, "E_H264_BFRAME: shutdown.h264 must be IPPP (0 B-frames)"); return false; }
    return true;
}

static bool checkParkGate(const char *vehPath, char *errBuf, size_t errCap)
{
    hk_telem::Reader rdr(vehPath ? vehPath : HK_VEHICLE_SHM_PATH);
    hk_telem::Snapshot snap{};
    if (!rdr.poll(snap, hk_monotonic_ms()) || !snap.vehicle_online) {
        setErr(errBuf, errCap, "E_PARK_GATE: vehicle telemetry offline; cannot verify P gear");
        return false;
    }
    if (snap.gear != 0u || snap.speed_kmh >= 0.1f) {
        char msg[128];
        std::snprintf(msg, sizeof(msg), "E_PARK_GATE: refused while gear=%s speed=%.1f km/h (must be P & 0 km/h)",
                      hk_telem::gearLabel(snap.gear), static_cast<double>(snap.speed_kmh));
        setErr(errBuf, errCap, msg);
        return false;
    }
    return true;
}

static inline void writeU32Le(uint8_t *dst, uint32_t v)
{
    dst[0] = static_cast<uint8_t>(v & 0xFFu);
    dst[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    dst[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    dst[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

static inline uint32_t readU32Le(const uint8_t *src)
{
    return static_cast<uint32_t>(src[0]) |
           (static_cast<uint32_t>(src[1]) << 8) |
           (static_cast<uint32_t>(src[2]) << 16) |
           (static_cast<uint32_t>(src[3]) << 24);
}

static bool fillPartHeader(uint32_t videoSize, uint8_t outHdr48[kPartHdrSize],
                           const uint8_t *hdrTemplate = nullptr)
{
    if (!outHdr48 || videoSize == 0u || videoSize > kBootMkvMaxSize) return false;
    const uint32_t entryTotal = (videoSize + static_cast<uint32_t>(kPartHdrSize) + 15u) & ~15u;
    if (entryTotal > kAnmLogoDlen) return false;

    if (hdrTemplate && std::memcmp(hdrTemplate, "PART", 4) == 0 &&
        readU32Le(hdrTemplate + 44) == static_cast<uint32_t>(kPartHdrSize)) {
        std::memcpy(outHdr48, hdrTemplate, kPartHdrSize);
        if (readU32Le(outHdr48 + 8) == 0u)  writeU32Le(outHdr48 + 8,  0x00000010u);
        if (readU32Le(outHdr48 + 12) == 0u) writeU32Le(outHdr48 + 12, 0x00000020u);
    } else {
        std::memset(outHdr48, 0, kPartHdrSize);
        writeU32Le(outHdr48 + 8,  0x00000010u); // +0x08: name offset (fixed on AE5i & AE7)
        writeU32Le(outHdr48 + 12, 0x00000020u); // +0x0C: meta offset (fixed on AE5i & AE7)
    }

    std::memcpy(outHdr48 + 0, "PART", 4);
    writeU32Le(outHdr48 + 4, entryTotal);
    std::memset(outHdr48 + 16, 0, 16);
    std::memcpy(outHdr48 + 16, "logo.mkv", 8);
    writeU32Le(outHdr48 + 40, videoSize);
    writeU32Le(outHdr48 + 44, static_cast<uint32_t>(kPartHdrSize));
    return true;
}

static bool buildPartContainer(const std::vector<uint8_t> &video, std::vector<uint8_t> &partOut,
                               const uint8_t *hdrTemplate = nullptr)
{
    if (video.empty() || video.size() > kBootMkvMaxSize) return false;
    uint8_t hdr[kPartHdrSize];
    if (!fillPartHeader(static_cast<uint32_t>(video.size()), hdr, hdrTemplate)) return false;
    partOut.assign(kAnmLogoDlen, 0u);
    std::memcpy(partOut.data(), hdr, kPartHdrSize);
    std::memcpy(partOut.data() + kPartHdrSize, video.data(), video.size());
    return true;
}

#ifdef __linux__
static bool findAnmLogoMtd(std::string &devPathOut, uint32_t &sizeOut, uint32_t &eraseSizeOut, char *errBuf, size_t errCap)
{
    FILE *fp = ::fopen("/proc/mtd", "rb");
    if (!fp) { setErr(errBuf, errCap, "E_MTD: cannot open /proc/mtd"); return false; }
    char line[256];
    bool found = false;
    while (::fgets(line, sizeof(line), fp)) {
        int idx = -1;
        unsigned int sz = 0, er = 0;
        char name[64] = {};
        if (std::sscanf(line, "mtd%d: %x %x \"%63[^\"]\"", &idx, &sz, &er, name) == 4) {
            // Hardcoded single whitelist: ONLY "anm_logo" is ever allowed!
            if (std::strcmp(name, "anm_logo") == 0 && idx >= 0) {
                char dp[32];
                std::snprintf(dp, sizeof(dp), "/dev/mtd%d", idx);
                devPathOut = dp;
                sizeOut = sz;
                eraseSizeOut = er;
                found = true;
                break;
            }
        }
    }
    ::fclose(fp);
    if (!found) { setErr(errBuf, errCap, "E_MTD: anm_logo partition not found in /proc/mtd"); return false; }
    return true;
}

static bool mtdReadGoodBytes(const std::string &devPath, size_t wantLen, std::vector<uint8_t> &out,
                             char *errBuf, size_t errCap)
{
    const int fd = ::open(devPath.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) { setErr(errBuf, errCap, "E_MTD_OPEN: cannot open mtd for read"); return false; }
    struct mtd_info_user mi{};
    if (::ioctl(fd, MEMGETINFO, &mi) != 0 || mi.erasesize == 0 || mi.size < wantLen) {
        ::close(fd);
        setErr(errBuf, errCap, "E_MTD_INFO: MEMGETINFO failed");
        return false;
    }
    out.resize(wantLen);
    size_t got = 0;
    for (uint64_t off = 0; off < mi.size && got < wantLen; off += mi.erasesize) {
        loff_t loff = static_cast<loff_t>(off);
        int bad = ::ioctl(fd, MEMGETBADBLOCK, &loff);
        if (bad > 0) continue; // skip bad block
        const size_t chunk = std::min<size_t>(mi.erasesize, wantLen - got);
        if (::lseek(fd, static_cast<off_t>(off), SEEK_SET) < 0) { ::close(fd); return false; }
        size_t pos = 0;
        while (pos < chunk) {
            const ssize_t r = ::read(fd, out.data() + got + pos, chunk - pos);
            if (r <= 0) {
                if (r < 0 && errno == EINTR) continue;
                ::close(fd);
                setErr(errBuf, errCap, "E_MTD_READ: short read");
                return false;
            }
            pos += static_cast<size_t>(r);
        }
        got += chunk;
    }
    ::close(fd);
    if (got != wantLen) { setErr(errBuf, errCap, "E_MTD_READ: insufficient good blocks"); return false; }
    return true;
}

static bool mtdWriteGoodBytes(const std::string &devPath, const std::vector<uint8_t> &image,
                              char *errBuf, size_t errCap)
{
    const int fd = ::open(devPath.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) { setErr(errBuf, errCap, "E_MTD_OPEN: cannot open mtd for write"); return false; }
    struct mtd_info_user mi{};
    if (::ioctl(fd, MEMGETINFO, &mi) != 0 || mi.erasesize == 0 || mi.writesize == 0) {
        ::close(fd);
        setErr(errBuf, errCap, "E_MTD_INFO: MEMGETINFO failed");
        return false;
    }
    if ((mi.flags & MTD_WRITEABLE) == 0) {
        ::close(fd);
        setErr(errBuf, errCap, "E_MTD_RO: anm_logo is not MTD_WRITEABLE");
        return false;
    }
    // Check good-block capacity first
    uint64_t goodBytes = 0;
    for (uint64_t off = 0; off < mi.size; off += mi.erasesize) {
        loff_t loff = static_cast<loff_t>(off);
        if (::ioctl(fd, MEMGETBADBLOCK, &loff) == 0) goodBytes += mi.erasesize;
    }
    if (goodBytes < image.size()) {
        ::close(fd);
        setErr(errBuf, errCap, "E_MTD_SPACE: image exceeds good-block capacity");
        return false;
    }

    size_t written = 0;
    std::vector<uint8_t> pageBuf(mi.writesize, 0xFFu);
    for (uint64_t off = 0; off < mi.size && written < image.size(); off += mi.erasesize) {
        loff_t loff = static_cast<loff_t>(off);
        if (::ioctl(fd, MEMGETBADBLOCK, &loff) > 0) continue;
        struct erase_info_user ei{};
        ei.start  = static_cast<uint32_t>(off);
        ei.length = mi.erasesize;
        if (::ioctl(fd, MEMERASE, &ei) != 0) {
            ::close(fd);
            setErr(errBuf, errCap, "E_MTD_ERASE: MEMERASE failed");
            return false;
        }
        const size_t blkWant = std::min<size_t>(mi.erasesize, image.size() - written);
        const size_t pages = (blkWant + mi.writesize - 1u) / mi.writesize;
        for (size_t p = 0; p < pages; ++p) {
            std::fill(pageBuf.begin(), pageBuf.end(), 0xFFu);
            const size_t cp = std::min<size_t>(mi.writesize, image.size() - written);
            std::memcpy(pageBuf.data(), image.data() + written, cp);
            if (::lseek(fd, static_cast<off_t>(off + p * mi.writesize), SEEK_SET) < 0) {
                ::close(fd);
                setErr(errBuf, errCap, "E_MTD_SEEK: lseek failed");
                return false;
            }
            const ssize_t w = ::write(fd, pageBuf.data(), mi.writesize);
            if (w != static_cast<ssize_t>(mi.writesize)) {
                ::close(fd);
                setErr(errBuf, errCap, "E_MTD_WRITE: page write failed");
                return false;
            }
            written += cp;
        }
    }
    ::close(fd);
    return written == image.size();
}

static bool flashAnmLogoWithVerify(const std::string &rootDir, const std::vector<uint8_t> &partImg,
                                   bool ensureBackup, char *errBuf, size_t errCap,
                                   const std::vector<uint8_t> *videoForTemplateRebuild = nullptr)
{
    std::string mtdDev;
    uint32_t mtdSz = 0, mtdErase = 0;
    if (!findAnmLogoMtd(mtdDev, mtdSz, mtdErase, errBuf, errCap)) return false;

    const std::string bakDir  = rootDir + "/backup";
    const std::string bakPath = bakDir + "/anm_logo.orig";
    const std::string shaPath = bakDir + "/anm_logo.orig.sha256";

    std::vector<uint8_t> origHdrBuf;
    if (ensureBackup && ::access(bakPath.c_str(), R_OK) != 0) {
        std::vector<uint8_t> orig;
        if (!mtdReadGoodBytes(mtdDev, kAnmLogoDlen, orig, errBuf, errCap)) return false;
        if (orig.size() < 4 || std::memcmp(orig.data(), "PART", 4) != 0) {
            setErr(errBuf, errCap, "E_BAK_MAGIC: existing anm_logo does not start with PART");
            return false;
        }
        char origHex[65];
        sha256Hex(orig.data(), orig.size(), origHex);
        if (!writeAtomicFile(bakPath, orig.data(), orig.size(), 0644) ||
            !writeAtomicFile(shaPath, reinterpret_cast<const uint8_t *>(origHex), 64, 0644)) {
            setErr(errBuf, errCap, "E_BAK_IO: failed to save anm_logo.orig backup");
            return false;
        }
        std::fprintf(stderr, "[HK-ANIM] factory backup saved %s sha256=%s\n", bakPath.c_str(), origHex);
        origHdrBuf.assign(orig.begin(), orig.begin() + std::min<size_t>(orig.size(), kPartHdrSize));
    } else if (videoForTemplateRebuild && ::access(bakPath.c_str(), R_OK) == 0) {
        std::vector<uint8_t> orig;
        if (readAllFile(bakPath.c_str(), orig, kAnmLogoDlen) && orig.size() >= kPartHdrSize) {
            origHdrBuf.assign(orig.begin(), orig.begin() + kPartHdrSize);
        }
    }

    std::vector<uint8_t> rebuiltPart;
    const std::vector<uint8_t> *imgToWrite = &partImg;
    if (videoForTemplateRebuild && origHdrBuf.size() == kPartHdrSize) {
        if (buildPartContainer(*videoForTemplateRebuild, rebuiltPart, origHdrBuf.data())) {
            imgToWrite = &rebuiltPart;
        }
    }

    char wantHex[65], gotHex[65];
    sha256Hex(imgToWrite->data(), imgToWrite->size(), wantHex);
    if (!mtdWriteGoodBytes(mtdDev, *imgToWrite, errBuf, errCap)) {
        // Attempt rollback if backup exists
        std::vector<uint8_t> orig;
        if (readAllFile(bakPath.c_str(), orig, kAnmLogoDlen)) {
            char rbErr[64];
            (void)mtdWriteGoodBytes(mtdDev, orig, rbErr, sizeof(rbErr));
        }
        return false;
    }

    std::vector<uint8_t> rb;
    if (!mtdReadGoodBytes(mtdDev, kAnmLogoDlen, rb, errBuf, errCap)) return false;
    sha256Hex(rb.data(), rb.size(), gotHex);
    if (std::strcmp(wantHex, gotHex) != 0) {
        setErr(errBuf, errCap, "E_MTD_VERIFY: readback SHA-256 mismatch; rolled back");
        std::vector<uint8_t> orig;
        if (readAllFile(bakPath.c_str(), orig, kAnmLogoDlen)) {
            char rbErr[64];
            (void)mtdWriteGoodBytes(mtdDev, orig, rbErr, sizeof(rbErr));
        }
        return false;
    }
    std::printf("OK anm_logo dev=%s sha256=%s\n", mtdDev.c_str(), gotHex);
    return true;
}

static int applyShutdownMount(const std::string &srcPath, char *errBuf, size_t errCap)
{
    if (::access(srcPath.c_str(), R_OK) != 0) {
        setErr(errBuf, errCap, "E_SHUT_SRC: missing active shutdown.h264");
        return 1;
    }
    if (::access(kShutdownTarget, F_OK) != 0) {
        setErr(errBuf, errCap, "E_SHUT_DST: /usr/local/share/shutdown.h264 missing");
        return 1;
    }
    (void)::umount2(kShutdownTarget, MNT_DETACH);
    if (::mount(srcPath.c_str(), kShutdownTarget, nullptr, MS_BIND, nullptr) != 0) {
        setErr(errBuf, errCap, "E_SHUT_MOUNT: MS_BIND failed");
        return 1;
    }
    (void)::mount(nullptr, kShutdownTarget, nullptr, MS_BIND | MS_REMOUNT | MS_RDONLY, nullptr);
    return 0;
}
#endif

} // namespace
} // namespace hk_anim

extern "C" int hk_anim_validate_boot_mkv(const char *path, char *err_buf, size_t err_cap)
{
    std::vector<uint8_t> data;
    if (!path || !hk_anim::readAllFile(path, data, hk_anim::kBootMkvMaxSize)) {
        hk_anim::setErr(err_buf, err_cap, "E_IO: cannot read boot.mkv or exceeds 56272 B");
        return 1;
    }
    return hk_anim::validateBootMkvBytes(data, err_buf, err_cap) ? 0 : 2;
}

extern "C" int hk_anim_validate_shutdown_h264(const char *path, char *err_buf, size_t err_cap)
{
    std::vector<uint8_t> data;
    if (!path || !hk_anim::readAllFile(path, data, 2 * 1024 * 1024)) {
        hk_anim::setErr(err_buf, err_cap, "E_IO: cannot read shutdown.h264");
        return 1;
    }
    return hk_anim::validateShutdownH264Bytes(data, err_buf, err_cap) ? 0 : 2;
}

extern "C" int hk_anim_build_part_header(uint32_t video_size, uint8_t out_hdr48[48])
{
    return hk_anim::fillPartHeader(video_size, out_hdr48, nullptr) ? 0 : 1;
}

extern "C" int hk_anim_restore_boot_mounts(const char *root_dir)
{
#ifdef __linux__
    const std::string root = (root_dir && root_dir[0]) ? root_dir : hk_anim::kDefaultRoot;
    const std::string active = root + "/active/shutdown.h264";
    if (::access(active.c_str(), R_OK) != 0) return 0;
    char err[128] = {};
    if (hk_anim_validate_shutdown_h264(active.c_str(), err, sizeof(err)) != 0) return 1;
    return hk_anim::applyShutdownMount(active, err, sizeof(err));
#else
    (void)root_dir;
    return 0;
#endif
}

extern "C" int hk_anim_main(int argc, char **argv)
{
    const char *rootEnv = std::getenv("HARUKAZE_ROOT");
    std::string rootDir = (rootEnv && rootEnv[0] == '/') ? rootEnv : hk_anim::kDefaultRoot;
    const char *vehPath = HK_VEHICLE_SHM_PATH;
    std::string mode, argPath;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--root") == 0 && i + 1 < argc) rootDir = argv[++i];
        else if (std::strcmp(argv[i], "--veh-shm") == 0 && i + 1 < argc) vehPath = argv[++i];
        else if (std::strcmp(argv[i], "--anim-apply") == 0 && i + 1 < argc) { mode = "anim-apply"; argPath = argv[++i]; }
        else if (std::strcmp(argv[i], "--anim-restore") == 0) { mode = "anim-restore"; }
        else if (std::strcmp(argv[i], "--shutdown-apply") == 0 && i + 1 < argc) { mode = "shut-apply"; argPath = argv[++i]; }
        else if (std::strcmp(argv[i], "--shutdown-restore") == 0) { mode = "shut-restore"; }
        else if (std::strcmp(argv[i], "--wallpaper-apply") == 0 && i + 1 < argc) { mode = "wall-apply"; argPath = argv[++i]; }
        else if (std::strcmp(argv[i], "--wallpaper-restore") == 0) { mode = "wall-restore"; }
    }

    char err[192] = {};
    if (mode == "anim-apply") {
        if (!hk_anim::checkParkGate(vehPath, err, sizeof(err))) {
            std::fprintf(stderr, "%s\n", err);
            return 10;
        }
        std::vector<uint8_t> video;
        if (!hk_anim::readAllFile(argPath.c_str(), video, hk_anim::kBootMkvMaxSize)) {
            std::fprintf(stderr, "E_IO: cannot read %s or size > 56272 B\n", argPath.c_str());
            return 11;
        }
        if (!hk_anim::validateBootMkvBytes(video, err, sizeof(err))) {
            std::fprintf(stderr, "%s\n", err);
            return 12;
        }
        std::vector<uint8_t> bakOrig;
        const uint8_t *hdrTmpl = nullptr;
        const std::string bakPath = rootDir + "/backup/anm_logo.orig";
        if (hk_anim::readAllFile(bakPath.c_str(), bakOrig, hk_anim::kAnmLogoDlen) &&
            bakOrig.size() >= hk_anim::kPartHdrSize) {
            hdrTmpl = bakOrig.data();
        }
        std::vector<uint8_t> part;
        if (!hk_anim::buildPartContainer(video, part, hdrTmpl)) {
            std::fprintf(stderr, "E_PART: failed to wrap PART container\n");
            return 13;
        }
#ifdef __linux__
        if (!hk_anim::flashAnmLogoWithVerify(rootDir, part, true, err, sizeof(err), &video)) {
            std::fprintf(stderr, "%s\n", err);
            return 14;
        }
        return 0;
#else
        char hx[65];
        hk_anim::sha256Hex(part.data(), part.size(), hx);
        std::printf("OK dryrun anm_logo sha256=%s\n", hx);
        return 0;
#endif
    }

    if (mode == "anim-restore") {
        if (!hk_anim::checkParkGate(vehPath, err, sizeof(err))) {
            std::fprintf(stderr, "%s\n", err);
            return 10;
        }
        const std::string bakPath = rootDir + "/backup/anm_logo.orig";
        std::vector<uint8_t> orig;
        if (!hk_anim::readAllFile(bakPath.c_str(), orig, hk_anim::kAnmLogoDlen) ||
            orig.size() != hk_anim::kAnmLogoDlen || std::memcmp(orig.data(), "PART", 4) != 0) {
            std::fprintf(stderr, "E_BAK: valid %s not found\n", bakPath.c_str());
            return 15;
        }
#ifdef __linux__
        if (!hk_anim::flashAnmLogoWithVerify(rootDir, orig, false, err, sizeof(err))) {
            std::fprintf(stderr, "%s\n", err);
            return 16;
        }
        return 0;
#else
        std::printf("OK dryrun restore\n");
        return 0;
#endif
    }

    if (mode == "shut-apply") {
        std::vector<uint8_t> data;
        if (!hk_anim::readAllFile(argPath.c_str(), data, 2 * 1024 * 1024)) {
            std::fprintf(stderr, "E_IO: cannot read %s\n", argPath.c_str());
            return 20;
        }
        if (!hk_anim::validateShutdownH264Bytes(data, err, sizeof(err))) {
            std::fprintf(stderr, "%s\n", err);
            return 21;
        }
        const std::string activePath = rootDir + "/active/shutdown.h264";
        if (!hk_anim::writeAtomicFile(activePath, data.data(), data.size(), 0644)) {
            std::fprintf(stderr, "E_IO: cannot write %s\n", activePath.c_str());
            return 22;
        }
#ifdef __linux__
        if (hk_anim::applyShutdownMount(activePath, err, sizeof(err)) != 0) {
            std::fprintf(stderr, "%s\n", err);
            return 23;
        }
#endif
        char hx[65];
        hk_anim::sha256Hex(data.data(), data.size(), hx);
        std::printf("OK shutdown bind sha256=%s\n", hx);
        return 0;
    }

    if (mode == "shut-restore") {
#ifdef __linux__
        (void)::umount2(hk_anim::kShutdownTarget, MNT_DETACH);
#endif
        ::unlink((rootDir + "/active/shutdown.h264").c_str());
        std::printf("OK shutdown restored\n");
        return 0;
    }

    if (mode == "wall-apply") {
        std::vector<uint8_t> img;
        if (!hk_anim::readAllFile(argPath.c_str(), img, 4 * 1024 * 1024)) {
            std::fprintf(stderr, "E_IO: cannot read wallpaper %s\n", argPath.c_str());
            return 30;
        }
        const std::string bakFlag = rootDir + "/backup/wall_applied.flag";
        if (::access(bakFlag.c_str(), F_OK) != 0) {
            const uint8_t one = '1';
            (void)hk_anim::writeAtomicFile(bakFlag, &one, 1, 0644);
        }
        ::mkdir(hk_anim::kUserWallDir, 0755);
        const std::string dst = std::string(hk_anim::kUserWallDir) + "/hk_theme_wall.png";
        if (!hk_anim::writeAtomicFile(dst, img.data(), img.size(), 0644)) {
            std::fprintf(stderr, "E_IO: cannot write %s\n", dst.c_str());
            return 31;
        }
        std::printf("OK wallpaper applied %s\n", dst.c_str());
        return 0;
    }

    if (mode == "wall-restore") {
        ::unlink((std::string(hk_anim::kUserWallDir) + "/hk_theme_wall.png").c_str());
        ::unlink((rootDir + "/backup/wall_applied.flag").c_str());
        std::printf("OK wallpaper restored\n");
        return 0;
    }

    std::fprintf(stderr, "usage: hkd --anim-apply <boot.mkv> | --anim-restore | "
                         "--shutdown-apply <shutdown.h264> | --shutdown-restore | "
                         "--wallpaper-apply <bg.png> | --wallpaper-restore\n");
    return 2;
}
