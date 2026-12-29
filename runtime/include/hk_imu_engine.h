#ifndef HK_IMU_ENGINE_H
#define HK_IMU_ENGINE_H

/*
 * HaruKaze Multi-Source Non-Blocking QMI8658 IMU Engine (v0.8.10)
 * Runs strictly in a nice(+10) background thread (zero Launcher main-thread I/O):
 *   1. Auto-loads /usr/local/drivers/qmi8658.ko (finit_module/init_module) + reads init_imu + sensordata
 *   2. Direct /dev/i2c-0..7 I2C_RDWR fallback (0x6A/0x6B, WHO_AM_I@0x00 == 0x05)
 *   3. GD32 VEHICLE_INFO1 raw_vi1[3..5] 12-byte 6-axis int16 piggyback channel
 *   4. Diagnostic trace in /tmp/hk-imu-diag.txt -> appended to hk-vehicle.txt
 */

#include "hk_vehicle_shm.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#ifndef HK_IMU_DIAG_TMP_PATH
#define HK_IMU_DIAG_TMP_PATH "/tmp/hk-imu-diag.txt"
#endif

#if defined(__arm__)
#ifndef __NR_init_module
#define __NR_init_module 128
#endif
#ifndef __NR_finit_module
#define __NR_finit_module 379
#endif
#endif

namespace hk_imu {

static const unsigned long kI2cTimeoutIoctl = 0x0702UL;
static const unsigned long kI2cRdwrIoctl    = 0x0707UL;
static const uint16_t      kI2cMRd          = 0x0001U;

struct RawI2cMsg {
    uint16_t addr;
    uint16_t flags;
    uint16_t len;
    uint8_t *buf;
};

struct RawI2cRdwrData {
    RawI2cMsg *msgs;
    uint32_t   nmsgs;
};

struct PublishedImu {
    bool     online;
    bool     calibrated;
    float    roll_deg;
    float    pitch_deg;
    float    lon_g;
    float    lat_g;
    float    max_lean_deg;
    int32_t  raw[6];
};

inline uint64_t monoMsNow()
{
    struct timespec ts;
    ts.tv_sec = 0;
    ts.tv_nsec = 0;
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000ULL +
           static_cast<uint64_t>(ts.tv_nsec / 1000000L);
}

inline int readSmallTextFile(const char *path, char *buf, size_t cap)
{
    if (!path || !buf || cap < 2) return -1;
    buf[0] = '\0';
    const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    const ssize_t n = ::read(fd, buf, cap - 1);
    ::close(fd);
    if (n < 0) {
        buf[0] = '\0';
        return -1;
    }
    buf[n] = '\0';
    return static_cast<int>(n);
}

inline void sanitizeOneLine(const char *src, char *dst, size_t cap)
{
    if (!dst || cap == 0) return;
    size_t j = 0;
    for (size_t i = 0; src && src[i] != '\0' && j + 1 < cap; ++i) {
        char c = src[i];
        if (c == '\r' || c == '\n' || c == '\t') c = ' ';
        if (c < 32 || c > 126) continue;
        if (c == ' ' && (j == 0 || dst[j - 1] == ' ')) continue;
        dst[j++] = c;
    }
    while (j > 0 && dst[j - 1] == ' ') --j;
    dst[j] = '\0';
}

inline bool parseSixIntsFlexible(const char *buf, int32_t out[6])
{
    if (!buf) return false;
    const char *p = buf;
    for (int i = 0; i < 6; ++i) {
        while (*p != '\0' && !((*p >= '0' && *p <= '9') || *p == '-' || *p == '+')) ++p;
        if (*p == '\0') return false;
        char *endp = nullptr;
        const long v = std::strtol(p, &endp, 10);
        if (endp == p) return false;
        out[i] = static_cast<int32_t>(v);
        p = endp;
    }
    return true;
}

class Engine
{
public:
    static Engine &instance()
    {
        static Engine inst;
        return inst;
    }

    void applyToSnapshot(HkVehicleShm *s)
    {
        if (!s) return;
        ensureStarted();

        const uint32_t vs = (vehSeq_ + 1u) | 1u;
        vehSeq_ = vs;
        __sync_synchronize();
        vehSpeedKmh_ = s->speed_kmh;
        vehRiding_   = ((s->flags & (HK_VFLAG_READY | HK_VFLAG_RIDING)) != 0u) ||
                       (s->gear != 0u) || (s->speed_kmh > 0.5f);
        vehVi1_[0]   = s->raw_vi1[3];
        vehVi1_[1]   = s->raw_vi1[4];
        vehVi1_[2]   = s->raw_vi1[5];
        std::memcpy(vehVi2_, s->raw_vi2, 24);
        std::memcpy(vehBatt_, s->raw_batt, 16);
        vehAe7_      = (s->flags & HK_VFLAG_PLATFORM_AE7) != 0u;
        __sync_synchronize();
        vehSeq_ = vs + 1u;

        PublishedImu snap;
        std::memset(&snap, 0, sizeof(snap));
        for (int tries = 0; tries < 3; ++tries) {
            const uint32_t s1 = pubSeq_;
            if (s1 & 1u) continue;
            __sync_synchronize();
            snap = pub_;
            __sync_synchronize();
            if (s1 == pubSeq_) break;
        }

        if (snap.online) {
            s->flags |= HK_VFLAG_IMU_ONLINE;
            s->valid_mask |= (1u << 5) | (1u << 6);
            if (snap.calibrated) s->flags |= HK_VFLAG_IMU_CALIBRATED;
            else                 s->flags &= ~HK_VFLAG_IMU_CALIBRATED;
            s->imu_roll_deg     = snap.roll_deg;
            s->imu_pitch_deg    = snap.pitch_deg;
            s->imu_lon_g        = snap.lon_g;
            s->imu_lat_g        = snap.lat_g;
            s->imu_max_lean_deg = snap.max_lean_deg;
            for (int i = 0; i < 6; ++i) s->imu_raw[i] = snap.raw[i];
        } else {
            s->flags &= ~(HK_VFLAG_IMU_ONLINE | HK_VFLAG_IMU_CALIBRATED);
            s->valid_mask &= ~((1u << 5) | (1u << 6));
            s->imu_roll_deg     = 0.0f;
            s->imu_pitch_deg    = 0.0f;
            s->imu_lon_g        = 0.0f;
            s->imu_lat_g        = 0.0f;
            s->imu_max_lean_deg = 0.0f;
            for (int i = 0; i < 6; ++i) s->imu_raw[i] = 0;
        }
    }

private:
    enum SourceKind { SrcNone = 0, SrcSysfs = 1, SrcDirectI2c = 2, SrcGd32Vi1 = 3, SrcSimMock = 4 };

    Engine()
    {
        std::memset(&pub_, 0, sizeof(pub_));
        std::memset(&cal_, 0, sizeof(cal_));
        setIdentityRot(cal_.rot);
        cal_.acc_norm_1g = 1000.0f;
        std::snprintf(koStatus_, sizeof(koStatus_), "untested");
        std::snprintf(initImuStatus_, sizeof(initImuStatus_), "none");
        std::snprintf(sysfsStatus_, sizeof(sysfsStatus_), "none");
        std::snprintf(i2cStatus_, sizeof(i2cStatus_), "unscanned");
    }

    static void setIdentityRot(float r[9])
    {
        std::memset(r, 0, sizeof(float) * 9);
        r[0] = 1.0f; r[4] = 1.0f; r[8] = 1.0f;
    }

    void ensureStarted()
    {
        if (__sync_bool_compare_and_swap(&started_, 0, 1)) {
            pthread_t tid;
            pthread_attr_t attr;
            ::pthread_attr_init(&attr);
            ::pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
            ::pthread_attr_setstacksize(&attr, 128 * 1024);
            if (::pthread_create(&tid, &attr, &Engine::threadEntry, this) != 0) {
                started_ = 0;
            }
            ::pthread_attr_destroy(&attr);
        }
    }

    static void *threadEntry(void *arg)
    {
        sigset_t mask;
        ::sigfillset(&mask);
        ::pthread_sigmask(SIG_BLOCK, &mask, nullptr);
        ::setpriority(PRIO_PROCESS, 0, 10);
        static_cast<Engine *>(arg)->workerLoop();
        return nullptr;
    }

    static bool isKernelModuleLoaded()
    {
        char buf[4096];
        if (readSmallTextFile("/proc/modules", buf, sizeof(buf)) <= 0) return false;
        return (std::strstr(buf, "qmi8658") != nullptr) || (std::strstr(buf, "qmi8610") != nullptr);
    }

    int loadSingleKoFile(const char *koPath)
    {
        const int fd = ::open(koPath, O_RDONLY | O_CLOEXEC);
        if (fd < 0) return -errno;
        int rc = -ENOSYS;
#ifdef __NR_finit_module
        if (::syscall(__NR_finit_module, fd, "", 0) == 0) {
            ::close(fd);
            return 0;
        }
        rc = -errno;
        if (rc == -EEXIST) { ::close(fd); return 0; }
#endif
#ifdef __NR_init_module
        struct stat st;
        if (::fstat(fd, &st) == 0 && st.st_size > 64 && st.st_size < (2 * 1024 * 1024)) {
            void *img = std::malloc(static_cast<size_t>(st.st_size));
            if (img) {
                ssize_t got = 0;
                while (got < st.st_size) {
                    const ssize_t r = ::pread(fd, static_cast<char *>(img) + got,
                                              static_cast<size_t>(st.st_size - got), got);
                    if (r <= 0) break;
                    got += r;
                }
                if (got == st.st_size) {
                    if (::syscall(__NR_init_module, img, static_cast<unsigned long>(got), "") == 0) rc = 0;
                    else { rc = -errno; if (rc == -EEXIST) rc = 0; }
                }
                std::free(img);
            }
        }
#endif
        ::close(fd);
        return rc;
    }

    void tryEnsureQmiKernelModule()
    {
        if (koAttempted_) return;
        koAttempted_ = true;
        if (isKernelModuleLoaded()) {
            std::snprintf(koStatus_, sizeof(koStatus_), "already_loaded");
            return;
        }
        static const char *kKoCandidates[] = {
            "/usr/local/drivers/qmi8658.ko",
            "/system/drivers/qmi8658.ko",
            "/application/drivers/qmi8658.ko",
            "/lib/modules/qmi8658.ko"
        };
        for (size_t i = 0; i < sizeof(kKoCandidates) / sizeof(kKoCandidates[0]); ++i) {
            if (::access(kKoCandidates[i], R_OK) != 0) continue;
            const int rc = loadSingleKoFile(kKoCandidates[i]);
            if (rc == 0) {
                std::snprintf(koStatus_, sizeof(koStatus_), "loaded_ok");
                ::usleep(50000);
            } else {
                std::snprintf(koStatus_, sizeof(koStatus_), "err_%d", -rc);
            }
            return;
        }
        std::snprintf(koStatus_, sizeof(koStatus_), "ko_not_found");
    }

    bool findSysfsNodes()
    {
        static const char *kKnownDirs[] = {
            "/sys/devices/virtual/misc/qmi8658/qmi8610",
            "/sys/devices/virtual/misc/qmi8610/qmi8610",
            "/sys/devices/virtual/misc/qmi8658",
            "/sys/class/misc/qmi8658/qmi8610",
            "/sys/class/misc/qmi8658/device"
        };
        for (size_t i = 0; i < sizeof(kKnownDirs) / sizeof(kKnownDirs[0]); ++i) {
            char sp[192];
            std::snprintf(sp, sizeof(sp), "%s/sensordata", kKnownDirs[i]);
            if (::access(sp, R_OK) == 0) {
                std::snprintf(sysfsDir_, sizeof(sysfsDir_), "%s", kKnownDirs[i]);
                std::snprintf(sensordataPath_, sizeof(sensordataPath_), "%s", sp);
                std::snprintf(initImuPath_, sizeof(initImuPath_), "%s/init_imu", kKnownDirs[i]);
                return true;
            }
        }
        DIR *d = ::opendir("/sys/bus/i2c/devices");
        if (d) {
            struct dirent *ent = nullptr;
            while ((ent = ::readdir(d)) != nullptr) {
                if (ent->d_name[0] == '.') continue;
                char sp[256];
                std::snprintf(sp, sizeof(sp), "/sys/bus/i2c/devices/%s/sensordata", ent->d_name);
                if (::access(sp, R_OK) == 0) {
                    std::snprintf(sysfsDir_, sizeof(sysfsDir_), "/sys/bus/i2c/devices/%s", ent->d_name);
                    std::snprintf(sensordataPath_, sizeof(sensordataPath_), "%s", sp);
                    std::snprintf(initImuPath_, sizeof(initImuPath_),
                                  "/sys/bus/i2c/devices/%s/init_imu", ent->d_name);
                    ::closedir(d);
                    return true;
                }
            }
            ::closedir(d);
        }
        return false;
    }

    void triggerSysfsInitImu()
    {
        if (initImuPath_[0] == '\0' || ::access(initImuPath_, R_OK) != 0) {
            std::snprintf(initImuStatus_, sizeof(initImuStatus_), "missing");
            return;
        }
        char buf[256];
        const int n = readSmallTextFile(initImuPath_, buf, sizeof(buf));
        if (n >= 0) {
            char clean[40];
            sanitizeOneLine(buf, clean, sizeof(clean));
            std::snprintf(initImuStatus_, sizeof(initImuStatus_), "ok(%s)", clean[0] ? clean : "empty");
            ::usleep(60000);
        } else {
            std::snprintf(initImuStatus_, sizeof(initImuStatus_), "err_%d", errno);
        }
        char enPath[220];
        std::snprintf(enPath, sizeof(enPath), "%s/enable", sysfsDir_);
        const int efd = ::open(enPath, O_WRONLY | O_CLOEXEC);
        if (efd >= 0) {
            const ssize_t w = ::write(efd, "1\n", 2);
            (void)w;
            ::close(efd);
        }
    }

    bool pollSysfsSample(int32_t out[6])
    {
        if (sensordataPath_[0] == '\0') return false;
        char buf[192];
        const int n = readSmallTextFile(sensordataPath_, buf, sizeof(buf));
        if (n <= 0) {
            std::snprintf(sysfsStatus_, sizeof(sysfsStatus_), "read_err_%d", errno);
            return false;
        }
        char clean[48];
        sanitizeOneLine(buf, clean, sizeof(clean));
        if (!parseSixIntsFlexible(buf, out)) {
            std::snprintf(sysfsStatus_, sizeof(sysfsStatus_), "parse_fail(%s)", clean);
            return false;
        }
        if (out[0] == 0 && out[1] == 0 && out[2] == 0) {
            std::snprintf(sysfsStatus_, sizeof(sysfsStatus_), "all_zero(%s)", clean);
            return false;
        }
        std::snprintf(sysfsStatus_, sizeof(sysfsStatus_), "ok(%s)", clean);
        return true;
    }

    static bool i2cReadRegs(int fd, uint16_t addr, uint8_t reg, uint8_t *dst, uint16_t len)
    {
        RawI2cMsg msgs[2];
        msgs[0].addr = addr; msgs[0].flags = 0;       msgs[0].len = 1;   msgs[0].buf = &reg;
        msgs[1].addr = addr; msgs[1].flags = kI2cMRd; msgs[1].len = len; msgs[1].buf = dst;
        RawI2cRdwrData io = { msgs, 2 };
        return (::ioctl(fd, kI2cRdwrIoctl, &io) >= 0);
    }

    static bool i2cWriteReg(int fd, uint16_t addr, uint8_t reg, uint8_t val)
    {
        uint8_t payload[2] = { reg, val };
        RawI2cMsg msg = { addr, 0, 2, payload };
        RawI2cRdwrData io = { &msg, 1 };
        return (::ioctl(fd, kI2cRdwrIoctl, &io) >= 0);
    }

    bool probeAndInitDirectI2c()
    {
        if (i2cFd_ >= 0) return true;
        char summary[96] = {};
        size_t slen = 0;

        for (int bus = 0; bus < 8; ++bus) {
            char devPath[32];
            std::snprintf(devPath, sizeof(devPath), "/dev/i2c-%d", bus);
            if (::access(devPath, R_OK | W_OK) != 0) {
                std::snprintf(devPath, sizeof(devPath), "/dev/i2c/%d", bus);
                if (::access(devPath, R_OK | W_OK) != 0) continue;
            }
            const int fd = ::open(devPath, O_RDWR | O_CLOEXEC);
            if (fd < 0) continue;
            (void)::ioctl(fd, kI2cTimeoutIoctl, 2UL);

            static const uint16_t kAddrs[2] = { 0x6AU, 0x6BU };
            for (int a = 0; a < 2; ++a) {
                uint8_t who = 0xFFU;
                if (i2cReadRegs(fd, kAddrs[a], 0x00U, &who, 1)) {
                    slen += static_cast<size_t>(std::snprintf(
                        summary + slen, sizeof(summary) - slen,
                        "%sb%d@%02x=%02x", slen ? "," : "", bus, kAddrs[a], who));
                    if (who == 0x05U) {
                        (void)i2cWriteReg(fd, kAddrs[a], 0x02U, 0x60U);
                        (void)i2cWriteReg(fd, kAddrs[a], 0x03U, 0x15U);
                        (void)i2cWriteReg(fd, kAddrs[a], 0x04U, 0x55U);
                        (void)i2cWriteReg(fd, kAddrs[a], 0x06U, 0x11U);
                        (void)i2cWriteReg(fd, kAddrs[a], 0x08U, 0x03U);
                        ::usleep(35000);
                        i2cFd_   = fd;
                        i2cBus_  = bus;
                        i2cAddr_ = kAddrs[a];
                        std::snprintf(i2cStatus_, sizeof(i2cStatus_), "active(bus%d@0x%02x)", bus, kAddrs[a]);
                        return true;
                    }
                }
            }
            if (slen + 16 < sizeof(summary)) {
                slen += static_cast<size_t>(std::snprintf(
                    summary + slen, sizeof(summary) - slen, "%sb%d:nack", slen ? "," : "", bus));
            }
            ::close(fd);
        }
        std::snprintf(i2cStatus_, sizeof(i2cStatus_), "%s", summary[0] ? summary : "no_dev_i2c");
        return false;
    }

    bool pollDirectI2cSample(int32_t out[6])
    {
        if (i2cFd_ < 0) return false;
        uint8_t raw12[12];
        if (!i2cReadRegs(i2cFd_, i2cAddr_, 0x35U, raw12, 12)) {
            ::close(i2cFd_);
            i2cFd_ = -1;
            return false;
        }
        for (int i = 0; i < 6; ++i) {
            out[i] = static_cast<int32_t>(static_cast<int16_t>(raw12[i * 2] | (raw12[i * 2 + 1] << 8)));
        }
        return (out[0] != 0 || out[1] != 0 || out[2] != 0);
    }

    bool pollGd32Vi2Sample(const uint8_t vi2[24], int32_t out[6])
    {
        uint16_t hi16 = 0, lo16 = 0;
        std::memcpy(&hi16, &vi2[6], 2);
        std::memcpy(&lo16, &vi2[22], 2);
        const uint32_t gpack = (static_cast<uint32_t>(hi16) << 16) | static_cast<uint32_t>(lo16);
        if ((gpack >> 30) != 0x2U) return false;

        int16_t ax = 0, ay = 0, az = 0;
        std::memcpy(&ax, &vi2[16], 2);
        std::memcpy(&ay, &vi2[18], 2);
        std::memcpy(&az, &vi2[20], 2);
        auto sext10 = [](uint32_t v) -> int32_t {
            v &= 0x3FFU;
            return (v & 0x200U) ? (static_cast<int32_t>(v) - 1024) : static_cast<int32_t>(v);
        };
        out[0] = static_cast<int32_t>(ax);
        out[1] = static_cast<int32_t>(ay);
        out[2] = static_cast<int32_t>(az);
        out[3] = sext10(gpack) << 4;
        out[4] = sext10(gpack >> 10) << 4;
        out[5] = sext10(gpack >> 20) << 4;
        const float n = std::sqrt(float(out[0]) * float(out[0]) +
                                  float(out[1]) * float(out[1]) +
                                  float(out[2]) * float(out[2]));
        return (n >= 150.0f && n <= 45000.0f);
    }

    bool pollGd32Vi1Sample(const int32_t vi1_3_5[3], int32_t out[6])
    {
        if ((vi1_3_5[0] | vi1_3_5[1] | vi1_3_5[2]) == 0) return false;
        const uint32_t w0 = static_cast<uint32_t>(vi1_3_5[0]);
        const uint32_t w1 = static_cast<uint32_t>(vi1_3_5[1]);
        const uint32_t w2 = static_cast<uint32_t>(vi1_3_5[2]);
        out[0] = static_cast<int32_t>(static_cast<int16_t>(w0 & 0xFFFFU));
        out[1] = static_cast<int32_t>(static_cast<int16_t>(w0 >> 16));
        out[2] = static_cast<int32_t>(static_cast<int16_t>(w1 & 0xFFFFU));
        out[3] = static_cast<int32_t>(static_cast<int16_t>(w1 >> 16));
        out[4] = static_cast<int32_t>(static_cast<int16_t>(w2 & 0xFFFFU));
        out[5] = static_cast<int32_t>(static_cast<int16_t>(w2 >> 16));
        const float n = std::sqrt(float(out[0]) * float(out[0]) +
                                  float(out[1]) * float(out[1]) +
                                  float(out[2]) * float(out[2]));
        return (n >= 150.0f && n <= 45000.0f);
    }

    bool pollGd32Ae7BattSample(const uint8_t batt[16], int32_t out[6])
    {
        if ((batt[15] & 0xE0u) != 0xA0u) return false;
        for (int i = 0; i < 6; ++i) {
            const uint16_t lo = static_cast<uint16_t>(batt[3 + i * 2]);
            const uint16_t hi = static_cast<uint16_t>(batt[4 + i * 2]);
            out[i] = static_cast<int32_t>(static_cast<int16_t>(lo | (hi << 8)));
        }
        const float n = std::sqrt(float(out[0]) * float(out[0]) +
                                  float(out[1]) * float(out[1]) +
                                  float(out[2]) * float(out[2]));
        return (n >= 150.0f && n <= 45000.0f);
    }

    void writeDiagTmp(SourceKind src)
    {
        static const char *kSrcNames[] = { "none", "sysfs_qmi8658", "direct_i2c", "gd32_vi2", "sim_mock" };
        char line[256];
        const int len = std::snprintf(
            line, sizeof(line),
            "src=%s ko=%s init_imu=%s sysfs=%s i2c=%s",
            kSrcNames[static_cast<int>(src)],
            koStatus_, initImuStatus_, sysfsStatus_, i2cStatus_);
        if (len <= 0 || std::strcmp(line, lastDiagLine_) == 0) return;
        std::snprintf(lastDiagLine_, sizeof(lastDiagLine_), "%s", line);

        const int fd = ::open(HK_IMU_DIAG_TMP_PATH ".tmp",
                              O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd >= 0) {
            const ssize_t w = ::write(fd, line, static_cast<size_t>(len));
            (void)w;
            ::close(fd);
            (void)::rename(HK_IMU_DIAG_TMP_PATH ".tmp", HK_IMU_DIAG_TMP_PATH);
        }
    }

    static bool isValidRotMatrix(const float R[9], float tol = 0.02f)
    {
        for (int i = 0; i < 9; ++i) {
            if (!std::isfinite(R[i])) return false;
        }
        const float r0[3] = { R[0], R[1], R[2] };
        const float r1[3] = { R[3], R[4], R[5] };
        const float r2[3] = { R[6], R[7], R[8] };
        const float n0 = std::sqrt(r0[0]*r0[0] + r0[1]*r0[1] + r0[2]*r0[2]);
        const float n1 = std::sqrt(r1[0]*r1[0] + r1[1]*r1[1] + r1[2]*r1[2]);
        const float n2 = std::sqrt(r2[0]*r2[0] + r2[1]*r2[1] + r2[2]*r2[2]);
        if (std::fabs(n0 - 1.0f) > tol || std::fabs(n1 - 1.0f) > tol || std::fabs(n2 - 1.0f) > tol) {
            return false;
        }
        const float d01 = r0[0]*r1[0] + r0[1]*r1[1] + r0[2]*r1[2];
        const float d02 = r0[0]*r2[0] + r0[1]*r2[1] + r0[2]*r2[2];
        const float d12 = r1[0]*r2[0] + r1[1]*r2[1] + r1[2]*r2[2];
        if (std::fabs(d01) > tol || std::fabs(d02) > tol || std::fabs(d12) > tol) {
            return false;
        }
        const float det = r0[0] * (r1[1]*r2[2] - r1[2]*r2[1])
                        - r0[1] * (r1[0]*r2[2] - r1[2]*r2[0])
                        + r0[2] * (r1[0]*r2[1] - r1[1]*r2[0]);
        return std::fabs(det - 1.0f) <= tol;
    }

    static void buildRodriguesToZ(float ux, float uy, float uz, float R[9])
    {
        const float vx = uy, vy = -ux, c = uz;
        const float s2 = vx * vx + vy * vy;
        if (s2 < 1e-6f || c < -0.999f) {
            setIdentityRot(R);
            if (c < 0.0f) { R[4] = -1.0f; R[8] = -1.0f; }
            return;
        }
        const float k = 1.0f / (1.0f + c);
        R[0] = 1.0f - k * vy * vy; R[1] = k * vx * vy;        R[2] = vy;
        R[3] = k * vx * vy;        R[4] = 1.0f - k * vx * vx; R[5] = -vx;
        R[6] = -vy;                R[7] = vx;                 R[8] = 1.0f - k * s2;
    }

    static float median3f(float a, float b, float c)
    {
        if (a > b) std::swap(a, b);
        if (b > c) std::swap(b, c);
        if (a > b) std::swap(a, b);
        return b;
    }

    static float inferGyroLsbPerDps(SourceKind src, float gNorm)
    {
        if (src == SrcGd32Vi1) return 32.0f;
        if (src == SrcDirectI2c) return 64.0f;
        if (gNorm > 2800.0f && gNorm <= 5600.0f) return 32.0f;
        if (gNorm > 6000.0f && gNorm < 11000.0f) {
            return (gNorm > 9000.0f && gNorm < 10500.0f) ? 1000.0f : 64.0f;
        }
        if (gNorm >= 11000.0f) return 128.0f;
        return 100.0f;
    }

    uint32_t expectedAxisVer() const { return vehAe7_ ? 3u : 2u; }

    void loadInitialCalibration()
    {
        std::memset(&cal_, 0, sizeof(cal_));
        setIdentityRot(cal_.rot);
        cal_.acc_norm_1g = 1000.0f;
        hk_imu_cal_default(&cal_);
        HkImuCalConfig shmTmp;
        std::memset(&shmTmp, 0, sizeof(shmTmp));
        const bool hasShm  = hk_imu_cal_load_shm(&shmTmp);
        const bool hasNand = hk_imu_cal_load_nand(&cal_, expectedAxisVer());
        if (!hasNand && hasShm) {
            cal_ = shmTmp;
            /* AE7 requires a trusted axis_ver=3 NAND contract; stale SHM matrices
             * from 0.9.0 (axis_ver=2, inverted axes) must not be reused. */
            if (vehAe7_) cal_.calibrated = 0u;
        }
        if (!cal_.calibrated || cal_.acc_norm_1g < 1500.0f || cal_.acc_norm_1g > 6500.0f ||
            !isValidRotMatrix(cal_.rot, 0.02f)) {
            cal_.calibrated = 0u;
            setIdentityRot(cal_.rot);
        }
        if (hasNand && !hasShm) {
            (void)hk_imu_cal_write_shm(&cal_);
        }
        lastCalReqSeq_ = cal_.calibrate_req_seq;
        calLoaded_     = true;
        calLoadedAe7_  = vehAe7_;
    }

    void checkCalibrationRequest()
    {
        if (calLoaded_ && calLoadedAe7_ != vehAe7_) {
            loadInitialCalibration();
        }
        HkImuCalConfig shmCfg;
        if (!hk_imu_cal_load_shm(&shmCfg)) return;
        if (shmCfg.calibrate_req_seq != lastCalReqSeq_) {
            lastCalReqSeq_ = shmCfg.calibrate_req_seq;
            calAccumN_ = 0;
            for (int i = 0; i < 6; ++i) calSum_[i] = 0.0;
            for (int i = 0; i < 3; ++i) rawCalSum_[i] = 0.0;
            calActive_ = true;
        }
    }

    void stepCalibrationAndAttitude(SourceKind src, const int32_t raw[6],
                                    float dtSec, float speedKmh, bool riding)
    {
        // Right-handed body pre-alignment (det = +1): X=Forward, Y=Left, Z=Up.
        // AE5i keeps the legacy (-Y,-X,-Z) mapping 100% unchanged; AE7 GD32
        // layout=6 uses (+Y,-X,+Z) for accel and (+Gy,-Gx,+Gz) for gyro.
        int32_t pre[6];
        if (vehAe7_) {
            pre[0] = +raw[1]; pre[1] = -raw[0]; pre[2] = +raw[2];
            pre[3] = +raw[4]; pre[4] = -raw[3]; pre[5] = +raw[5];
        } else {
            pre[0] = -raw[1]; pre[1] = -raw[0]; pre[2] = -raw[2];
            pre[3] = -raw[4]; pre[4] = -raw[3]; pre[5] = -raw[5];
        }

        if (calActive_) {
            for (int i = 0; i < 6; ++i) calSum_[i] += static_cast<double>(pre[i]);
            for (int i = 0; i < 3; ++i) rawCalSum_[i] += static_cast<double>(raw[i]);
            if (++calAccumN_ >= 30) {
                calActive_ = false;
                const float ax = static_cast<float>(calSum_[0] / 30.0);
                const float ay = static_cast<float>(calSum_[1] / 30.0);
                const float az = static_cast<float>(calSum_[2] / 30.0);
                const float g0 = std::sqrt(ax * ax + ay * ay + az * az);
                if (g0 >= 1500.0f && g0 <= 6500.0f) {
                    const float ux = ax / g0, uy = ay / g0, uz = az / g0;
                    float tmpRot[9];
                    buildRodriguesToZ(ux, uy, uz, tmpRot);
                    const float ru0 = tmpRot[0] * ux + tmpRot[1] * uy + tmpRot[2] * uz;
                    const float ru1 = tmpRot[3] * ux + tmpRot[4] * uy + tmpRot[5] * uz;
                    const float ru2 = tmpRot[6] * ux + tmpRot[7] * uy + tmpRot[8] * uz - 1.0f;
                    const float alignErr = std::sqrt(ru0 * ru0 + ru1 * ru1 + ru2 * ru2);
                    if (alignErr < 1e-4f && isValidRotMatrix(tmpRot, 1e-4f)) {
                        std::memcpy(cal_.rot, tmpRot, sizeof(tmpRot));
                        cal_.acc_norm_1g       = g0;
                        cal_.mount_roll_deg    = std::atan2(uy, uz) * 57.2957795f;
                        cal_.mount_pitch_deg   = std::atan2(ux, std::sqrt(uy * uy + uz * uz)) * 57.2957795f;
                        cal_.gyro_bias[0]      = static_cast<float>(calSum_[3] / 30.0);
                        cal_.gyro_bias[1]      = static_cast<float>(calSum_[4] / 30.0);
                        cal_.gyro_bias[2]      = static_cast<float>(calSum_[5] / 30.0);
                        const double rmx = rawCalSum_[0] / 30.0;
                        const double rmy = rawCalSum_[1] / 30.0;
                        const double rmz = rawCalSum_[2] / 30.0;
                        const double rn  = std::sqrt(rmx * rmx + rmy * rmy + rmz * rmz);
                        if (rn >= 1500.0 && rn <= 6500.0) {
                            cal_.raw_g0[0]    = static_cast<int16_t>(::lround(rmx * 4096.0 / rn));
                            cal_.raw_g0[1]    = static_cast<int16_t>(::lround(rmy * 4096.0 / rn));
                            cal_.raw_g0[2]    = static_cast<int16_t>(::lround(rmz * 4096.0 / rn));
                            cal_.raw_g0_valid = 1u;
                        } else {
                            cal_.raw_g0_valid = 0u;
                        }
                        cal_.calibrated        = 1u;
                        cal_.calibrate_req_seq = lastCalReqSeq_;
                        (void)hk_imu_cal_save_all(&cal_, expectedAxisVer());
                        filtInit_      = false;
                        rollDeg_       = 0.0f;
                        pitchDeg_      = 0.0f;
                        lonG_          = 0.0f;
                        latG_          = 0.0f;
                        maxLeanDeg_    = 0.0f;
                        maxLeanConsec_ = 0;
                        linHistIdx_    = 0;
                        for (int k = 0; k < 3; ++k) {
                            linLonHist_[k] = 0.0f;
                            linLatHist_[k] = 0.0f;
                        }
                    }
                }
            }
        }

        const float ax = static_cast<float>(pre[0]);
        const float ay = static_cast<float>(pre[1]);
        const float az = static_cast<float>(pre[2]);
        const float rawNorm = std::sqrt(ax * ax + ay * ay + az * az);
        if (rawNorm < 8.0f) return;

        if (liveNorm_ < 8.0f) liveNorm_ = rawNorm;
        else                  liveNorm_ += 0.05f * (rawNorm - liveNorm_);

        const float gBase = (cal_.calibrated && cal_.acc_norm_1g >= 8.0f) ? cal_.acc_norm_1g : liveNorm_;
        const float *R = cal_.calibrated ? cal_.rot : kIdentityRot_;

        const float bx = (R[0] * ax + R[1] * ay + R[2] * az) / gBase;
        const float by = (R[3] * ax + R[4] * ay + R[5] * az) / gBase;
        const float bz = (R[6] * ax + R[7] * ay + R[8] * az) / gBase;
        const float aNorm = std::sqrt(bx * bx + by * by + bz * bz);
        /* Transient pothole shock: cut accelerometer correction weight to 1/5
         * while leaving steady-state complementary gain untouched. */
        const bool highShock = std::fabs(aNorm - 1.0f) > 0.15f;

        const float gScale = inferGyroLsbPerDps(src, gBase);
        const float dgx = (static_cast<float>(pre[3]) - cal_.gyro_bias[0]) / gScale;
        const float dgy = (static_cast<float>(pre[4]) - cal_.gyro_bias[1]) / gScale;
        const float dgz = (static_cast<float>(pre[5]) - cal_.gyro_bias[2]) / gScale;

        const float wx = R[0] * dgx + R[1] * dgy + R[2] * dgz;
        const float wy = R[3] * dgx + R[4] * dgy + R[5] * dgz;
        const float wz = R[6] * dgx + R[7] * dgy + R[8] * dgz;

        const float accRoll  = std::atan2(by, bz) * 57.2957795f;
        const float accPitch = std::atan2(bx, std::sqrt(by * by + bz * bz)) * 57.2957795f;

        float refRoll = accRoll;
        if (speedKmh > 2.0f && std::fabs(wz) > 1.5f && std::fabs(wz) < 120.0f) {
            const float vMs = speedKmh * (1.0f / 3.6f);
            const float wzRad = wz * 0.0174532925f;
            const float centRoll = std::atan2(-vMs * wzRad, 9.80665f) * 57.2957795f;
            if ((centRoll * accRoll) >= 0.0f || std::fabs(by) < 0.25f) {
                const float wCent = std::min(0.65f, (speedKmh - 2.0f) / 30.0f);
                refRoll = (1.0f - wCent) * accRoll + wCent * centRoll;
            }
        }

        if (!filtInit_) {
            rollDeg_  = refRoll;
            pitchDeg_ = accPitch;
            const float rr = rollDeg_  * 0.0174532925f;
            const float pr = pitchDeg_ * 0.0174532925f;
            const float rawLinLon = std::max(-1.50f, std::min(1.50f, +(bx - std::sin(pr))));
            const float rawLinLat = std::max(-1.50f, std::min(1.50f, -(by - (std::cos(pr) * std::sin(rr)))));
            lonG_     = rawLinLon;
            latG_     = rawLinLat;
            for (int k = 0; k < 3; ++k) {
                linLonHist_[k] = rawLinLon;
                linLatHist_[k] = rawLinLat;
            }
            linHistIdx_ = 0;
            filtInit_ = true;
        } else {
            const float alpha = (speedKmh < 2.5f) ? 0.72f : 0.88f;
            const float accW = (1.0f - alpha) * (highShock ? 0.2f : 1.0f);
            const float gyroW = 1.0f - accW;
            const float shockMag = std::fabs(aNorm - 1.0f);
            /* While riding, non-1g acceleration is linear thrust/braking, not hill pitch. */
            const bool ridingLinAccel = (speedKmh >= 2.5f && shockMag > 0.04f);
            const float pitchAccW = ridingLinAccel ? (accW * 0.05f) : accW;
            const float pitchGyroW = 1.0f - pitchAccW;
            const float clampedWx = std::max(-180.0f, std::min(180.0f, wx));
            const float clampedWy = std::max(-180.0f, std::min(180.0f, wy));
            rollDeg_  = gyroW * (rollDeg_  + clampedWx * dtSec) + accW * refRoll;
            pitchDeg_ = pitchGyroW * (pitchDeg_ - clampedWy * dtSec) + pitchAccW * accPitch;
            const float rr = rollDeg_  * 0.0174532925f;
            const float pr = pitchDeg_ * 0.0174532925f;
            const float rawLinLon = +(bx - std::sin(pr));
            const float rawLinLat = -(by - (std::cos(pr) * std::sin(rr)));
            linLonHist_[linHistIdx_] = rawLinLon;
            linLatHist_[linHistIdx_] = rawLinLat;
            linHistIdx_ = (linHistIdx_ + 1) % 3;
            const float medLinLon = std::max(-1.80f, std::min(1.80f,
                median3f(linLonHist_[0], linLonHist_[1], linLonHist_[2])));
            const float medLinLat = std::max(-1.80f, std::min(1.80f,
                median3f(linLatHist_[0], linLatHist_[1], linLatHist_[2])));
            /* Gate vertical bump/pothole shocks while keeping linear riding accel/brake responsive. */
            const float gGain = (shockMag > 0.35f) ? 0.04f
                              : (shockMag > 0.25f) ? 0.10f
                                                   : 0.18f;
            lonG_ = std::max(-1.50f, std::min(1.50f, lonG_ + gGain * (medLinLon - lonG_)));
            latG_ = std::max(-1.50f, std::min(1.50f, latG_ + gGain * (medLinLat - latG_)));
            if (speedKmh < 0.5f && !riding &&
                std::fabs(lonG_) < 0.08f && std::fabs(latG_) < 0.08f) {
                lonG_ *= 0.85f;
                latG_ *= 0.85f;
            }
        }

        rollDeg_  = std::max(-89.0f, std::min(89.0f, rollDeg_));
        pitchDeg_ = std::max(-89.0f, std::min(89.0f, pitchDeg_));
        float outLonG = (std::fabs(lonG_) < 0.015f) ? 0.0f : std::max(-1.50f, std::min(1.50f, lonG_));
        float outLatG = (std::fabs(latG_) < 0.015f) ? 0.0f : std::max(-1.50f, std::min(1.50f, latG_));
        const float outComb = std::sqrt(outLonG * outLonG + outLatG * outLatG);
        if (outComb > 1.50f) {
            const float scale = 1.50f / outComb;
            outLonG *= scale;
            outLatG *= scale;
        }

        if (riding) {
            const float absRoll = std::fabs(rollDeg_);
            /* Peak refresh needs 2 consecutive non-shock beats above the peak. */
            if (!highShock && absRoll > maxLeanDeg_) {
                if (++maxLeanConsec_ >= 2) {
                    maxLeanDeg_ = absRoll;
                    maxLeanConsec_ = 0;
                }
            } else {
                maxLeanConsec_ = 0;
            }
        }

        const uint32_t ps = (pubSeq_ + 1u) | 1u;
        pubSeq_ = ps;
        __sync_synchronize();
        pub_.online       = true;
        pub_.calibrated   = (cal_.calibrated != 0u);
        pub_.roll_deg     = rollDeg_;
        pub_.pitch_deg    = pitchDeg_;
        pub_.lon_g        = outLonG;
        pub_.lat_g        = outLatG;
        pub_.max_lean_deg = maxLeanDeg_;
        for (int i = 0; i < 6; ++i) pub_.raw[i] = raw[i];
        __sync_synchronize();
        pubSeq_ = ps + 1u;
    }

    void publishOffline()
    {
        if (!pub_.online) return;
        const uint32_t ps = (pubSeq_ + 1u) | 1u;
        pubSeq_ = ps;
        __sync_synchronize();
        pub_.online = false;
        __sync_synchronize();
        pubSeq_ = ps + 1u;
    }

    void workerLoop()
    {
        loadInitialCalibration();
        uint64_t lastSampleMs = monoMsNow();
        uint64_t lastProbeMs  = 0;
        int      staleTicks   = 0;

        for (;;) {
            const uint64_t nowMs = monoMsNow();
            float dtSec = static_cast<float>(nowMs - lastSampleMs) * 0.001f;
            if (dtSec < 0.01f || dtSec > 0.5f) dtSec = 0.05f;
            lastSampleMs = nowMs;

            checkCalibrationRequest();

            float   spd = 0.0f;
            bool    riding = false;
            bool    ae7 = false;
            int32_t vi1[3] = { 0, 0, 0 };
            uint8_t vi2[24] = {};
            uint8_t batt[16] = {};
            for (int t = 0; t < 2; ++t) {
                const uint32_t s1 = vehSeq_;
                if (s1 & 1u) continue;
                __sync_synchronize();
                spd    = vehSpeedKmh_;
                riding = vehRiding_;
                ae7    = vehAe7_;
                vi1[0] = vehVi1_[0];
                vi1[1] = vehVi1_[1];
                vi1[2] = vehVi1_[2];
                std::memcpy(vi2, vehVi2_, 24);
                std::memcpy(batt, vehBatt_, 16);
                __sync_synchronize();
                if (s1 == vehSeq_) break;
            }

            int32_t    raw[6] = { 0, 0, 0, 0, 0, 0 };
            SourceKind gotSrc = SrcNone;
            bool       hwProbedNow = false;

            // 1. Active Linux sysfs / direct I2C paths (only if already discovered).
            if (sensordataPath_[0] != '\0') {
                if (pollSysfsSample(raw)) {
                    gotSrc = SrcSysfs;
                } else if (!sysfsReinitDone_) {
                    sysfsReinitDone_ = true;
                    triggerSysfsInitImu();
                    if (pollSysfsSample(raw)) gotSrc = SrcSysfs;
                }
            }
            if (gotSrc == SrcNone && i2cFd_ >= 0 && pollDirectI2cSample(raw)) {
                gotSrc = SrcDirectI2c;
            }

            // 2. Pure-memory GD32 piggyback path (zero syscalls; checked BEFORE hw re-probing).
            if (gotSrc == SrcNone) {
                if (ae7) {
                    if (pollGd32Ae7BattSample(batt, raw)) gotSrc = SrcGd32Vi1;
                } else if (pollGd32Vi2Sample(vi2, raw) || pollGd32Vi1Sample(vi1, raw)) {
                    gotSrc = SrcGd32Vi1;
                }
            }

            // 3. One-shot boot probe + single 5 s retry for soldered Linux QMI8658, then stop forever.
            if (gotSrc == SrcNone && hwProbeCount_ < 2 &&
                (lastProbeMs == 0 || nowMs - lastProbeMs >= 5000ULL)) {
                hwProbedNow = true;
                ++hwProbeCount_;
                lastProbeMs = nowMs;
                if (sensordataPath_[0] == '\0') {
                    tryEnsureQmiKernelModule();
                    if (findSysfsNodes()) triggerSysfsInitImu();
                    if (sensordataPath_[0] != '\0' && pollSysfsSample(raw)) gotSrc = SrcSysfs;
                }
                if (gotSrc == SrcNone && i2cFd_ < 0) {
                    (void)probeAndInitDirectI2c();
                    if (i2cFd_ >= 0 && pollDirectI2cSample(raw)) gotSrc = SrcDirectI2c;
                }
            }

            // 4. Simulation mock fallback (throttled to 0.5 Hz when offline).
            if (gotSrc == SrcNone && (lastSimCheckMs_ == 0 || nowMs - lastSimCheckMs_ >= 2000ULL)) {
                lastSimCheckMs_ = nowMs;
                if (::access("/tmp/hk-imu-sim.txt", R_OK) == 0) {
                    char mbuf[128];
                    if (readSmallTextFile("/tmp/hk-imu-sim.txt", mbuf, sizeof(mbuf)) > 0 &&
                        parseSixIntsFlexible(mbuf, raw) &&
                        (raw[0] != 0 || raw[1] != 0 || raw[2] != 0)) {
                        gotSrc = SrcSimMock;
                    }
                }
            }

            if (!diagWrittenOnce_ || gotSrc != lastDiagSrc_ || hwProbedNow) {
                diagWrittenOnce_ = true;
                lastDiagSrc_ = gotSrc;
                writeDiagTmp(gotSrc);
            }

            if (gotSrc != SrcNone) {
                staleTicks = 0;
                stepCalibrationAndAttitude(gotSrc, raw, dtSec, spd, riding);
            } else {
                if (++staleTicks >= 20) {
                    staleTicks = 20;
                    publishOffline();
                }
                ::usleep(staleTicks >= 20 ? 500000 : 250000);
                continue;
            }
            ::usleep(50000);
        }
    }

    static constexpr float kIdentityRot_[9] = {
        1.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f,
        0.0f, 0.0f, 1.0f
    };

    volatile int      started_       = 0;
    volatile uint32_t pubSeq_        = 0;
    PublishedImu      pub_;

    volatile uint32_t vehSeq_        = 0;
    float             vehSpeedKmh_   = 0.0f;
    bool              vehRiding_     = false;
    bool              vehAe7_        = false;
    int32_t           vehVi1_[3]     = { 0, 0, 0 };
    uint8_t           vehVi2_[24]    = {};
    uint8_t           vehBatt_[16]   = {};

    HkImuCalConfig    cal_;
    bool              calLoaded_     = false;
    bool              calLoadedAe7_  = false;
    uint32_t          lastCalReqSeq_ = 0;
    bool              calActive_     = false;
    int               calAccumN_     = 0;
    double            calSum_[6]     = {};
    double            rawCalSum_[3]  = {};

    bool              filtInit_      = false;
    float             liveNorm_      = 0.0f;
    float             rollDeg_       = 0.0f;
    float             pitchDeg_      = 0.0f;
    float             lonG_          = 0.0f;
    float             latG_          = 0.0f;
    float             linLonHist_[3] = {};
    float             linLatHist_[3] = {};
    int               linHistIdx_    = 0;
    float             maxLeanDeg_    = 0.0f;
    int               maxLeanConsec_ = 0;

    bool              koAttempted_     = false;
    bool              sysfsReinitDone_ = false;
    int               hwProbeCount_    = 0;
    uint64_t          lastSimCheckMs_  = 0;
    SourceKind        lastDiagSrc_     = SrcNone;
    bool              diagWrittenOnce_ = false;
    char              sysfsDir_[160]       = {};
    char              sensordataPath_[192] = {};
    char              initImuPath_[192]    = {};

    int               i2cFd_   = -1;
    int               i2cBus_  = -1;
    uint16_t          i2cAddr_ = 0;

    char              koStatus_[48]       = {};
    char              initImuStatus_[64]  = {};
    char              sysfsStatus_[64]    = {};
    char              i2cStatus_[96]      = {};
    char              lastDiagLine_[256]  = {};
};

constexpr float Engine::kIdentityRot_[9];

} // namespace hk_imu

#endif // HK_IMU_ENGINE_H
