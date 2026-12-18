#ifndef HK_VEHICLE_SHM_H
#define HK_VEHICLE_SHM_H

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <stdlib.h>
#include <math.h>
#include <errno.h>

#define HK_VEHICLE_SHM_PATH  "/tmp/hk-vehicle.shm"
/* JeeTerm file-manager visible text snapshot (yaffs2: keep names <= 15 chars). */
#define HK_VEHICLE_DIR_PATH  "/media/flash/userdata/harukaze"
#define HK_VEHICLE_TXT_PATH  "/media/flash/userdata/harukaze/hk-vehicle.txt"
#define HK_VEHICLE_TMP_PATH  "/media/flash/userdata/harukaze/.hkv.tmp"
#define HK_VEHICLE_SHM_MAGIC 0x48564b48u /* 'HKVH' */
#define HK_VEHICLE_SHM_VER   1u
#define HK_VEHICLE_RING_LEN  120u        /* 2 Hz * 60s 历史波形缓冲 */

enum HkVehicleFlags {
    HK_VFLAG_VALID          = 1u << 0,
    HK_VFLAG_KL15_ON        = 1u << 1,
    HK_VFLAG_READY          = 1u << 2,
    HK_VFLAG_RIDING         = 1u << 3,
    HK_VFLAG_TCS_ACTIVE     = 1u << 4,
    HK_VFLAG_ABS_FAULT      = 1u << 5,
    HK_VFLAG_CRUISE         = 1u << 6,
    HK_VFLAG_AUTO_HOLD      = 1u << 7,
    HK_VFLAG_SIDE_STAND     = 1u << 8,
    HK_VFLAG_CHARGING       = 1u << 9,
    HK_VFLAG_REGEN_ACTIVE   = 1u << 10,
    HK_VFLAG_CURR_ESTIMATED = 1u << 11,
    HK_VFLAG_ECU_CAL_APPLIED = 1u << 16 /* Runtime finished ECU power/voltage/speed calibration + P/V current estimate */
};

struct HkVehicleShm {
    uint32_t magic;
    uint32_t version;
    volatile uint32_t seq;     /* Seqlock: 奇数=写入中, 偶数=快照有效 */
    uint32_t flags;

    uint64_t mono_ms;
    uint32_t sample_count;
    uint8_t  gear;             /* 0=P, 1=H, 2=D, 3=R */
    uint8_t  ride_mode;        /* 原始表显/驾驶模式低字节 */
    uint8_t  bike_type;        /* sysState bit9..12 */
    uint8_t  battery_type;     /* mcucom_get_BatteryType() 2-bit */

    /* 1. 动力线 (100ms) */
    float    speed_kmh;
    float    power_w;          /* 正=驱动输出, 负=动能回收 */
    int32_t  rpm;
    int32_t  throttle_raw;
    int16_t  motor_temp_c;
    int16_t  ctrl_temp_c;

    /* 2. 计量与车况线 (1s) */
    float    pack_voltage_v;
    float    pack_current_a;
    int16_t  pack_temp_c;
    int16_t  soc_pct;
    float    est_range_km;
    float    odo_km;
    float    batt_12v_v;
    uint16_t front_tire_kpa;
    uint16_t rear_tire_kpa;
    int16_t  front_tire_c;
    int16_t  rear_tire_c;

    /* 3. 本次上电会话后台连续积分 */
    float    max_speed_kmh;
    float    avg_speed_kmh;
    float    max_power_kw;
    float    max_bus_current_a;
    double   trip_distance_km;
    double   trip_energy_wh;
    double   regen_energy_wh;
    float    trip_wh_per_km;

    /* 4. 60 秒历史波形环形队列 (2 Hz) */
    uint16_t ring_head;
    uint16_t ring_count;
    int16_t  power_ring_10w[HK_VEHICLE_RING_LEN];
    uint16_t speed_ring_10x[HK_VEHICLE_RING_LEN];

    /* 5. 原始结构体无损镜像 (按 AE5i 1.01.15 反汇编精确尺寸对齐) */
    int32_t  raw_vi1[7];       /* +0x0c, 28B */
    uint8_t  raw_vi2[24];      /* +0x28, 24B */
    uint8_t  raw_vi3[20];      /* +0x40, 20B */
    uint32_t raw_lamp[4];      /* +0x54, 16B */
    uint8_t  raw_batt[16];     /* +0x64, 16B */
    int32_t  raw_trip_tot[6];  /* +0xc8, 24B */
    int32_t  raw_trip1[6];     /* +0xe0, 24B */
    uint8_t  raw_tire[40];     /* +0x14c, 40B */
    uint32_t raw_sys[2];       /* +0x176, 8B */
    uint8_t  raw_charger[32];  /* +0x1dc, 32B */
    uint8_t  raw_pilot[8];     /* +0x1fc, 7B padded to 8B */
    int32_t  raw_power_on;     /* +0x204 */
    int32_t  raw_acc_stat;     /* +0x11c */
    uint8_t  raw_cfride;       /* +0x1438 */
    uint8_t  reserved[3];
};

static inline bool hk_vehicle_read_snapshot(const HkVehicleShm *shm, HkVehicleShm *out)
{
    if (!shm || !out) return false;
    for (int attempt = 0; attempt < 4; ++attempt) {
        const uint32_t s1 = shm->seq;
        __sync_synchronize();
        if (s1 == 0u || (s1 & 1u) != 0u) continue;
        memcpy(out, shm, sizeof(HkVehicleShm));
        __sync_synchronize();
        if (shm->seq == s1 && out->magic == HK_VEHICLE_SHM_MAGIC &&
            out->version == HK_VEHICLE_SHM_VER) {
            return true;
        }
    }
    return false;
}

static inline void hk_vehicle_append_hex(char *dst, size_t cap, const uint8_t *src, size_t n)
{
    size_t pos = strlen(dst);
    for (size_t i = 0; i < n && pos + 4 < cap; ++i) {
        pos += (size_t)snprintf(dst + pos, cap - pos, "%02X%s", src[i], (i + 1 < n) ? " " : "");
    }
}

/* Shared formatter (runtime collector + Purser "export snapshot" button). Returns text length or -1. */
static inline int hk_vehicle_format_txt(const HkVehicleShm *s, char *buf, size_t cap)
{
    if (!s || !buf || cap < 256) return -1;
    static const char *kGears[4] = { "P", "H", "D", "R" };
    int n = snprintf(
        buf, cap,
        "seq=%u samples=%u mono_ms=%llu flags=0x%04x\n"
        "gear=%s mode=%u bike_type=%u batt_type=%u kl15=%d cfride=%u\n"
        "speed=%.1f km/h (max=%.1f avg=%.1f) rpm=%d throttle_raw=%d\n"
        "power=%.1f W (max=%.2f kW) volt=%.1f V curr=%.1f A (%s)\n"
        "soc=%d%% range=%.0f km odo=%.1f km batt12v=%.2f V\n"
        "temp: motor=%d C ctrl=%d C pack=%d C\n"
        "trip: dist=%.3f km energy=%.2f Wh regen=%.2f Wh eff=%.1f Wh/km\n"
        "raw_vi1(7xi32): %d, %d, %d, %d, %d, %d, %d\n"
        "raw_trip_tot  : %d, %d, %d, %d, %d, %d\n"
        "raw_sys(2xu32): 0x%08x, 0x%08x\n"
        "raw_batt(16B) : ",
        s->seq, s->sample_count,
        (unsigned long long)s->mono_ms, s->flags,
        kGears[s->gear & 3u], s->ride_mode, s->bike_type, s->battery_type,
        s->raw_power_on, s->raw_cfride,
        s->speed_kmh, s->max_speed_kmh, s->avg_speed_kmh,
        s->rpm, s->throttle_raw,
        s->power_w, s->max_power_kw, s->pack_voltage_v, s->pack_current_a,
        (s->flags & HK_VFLAG_CURR_ESTIMATED) ? "est=P/V" : "direct",
        s->soc_pct, s->est_range_km, s->odo_km, s->batt_12v_v,
        s->motor_temp_c, s->ctrl_temp_c, s->pack_temp_c,
        s->trip_distance_km, s->trip_energy_wh, s->regen_energy_wh, s->trip_wh_per_km,
        s->raw_vi1[0], s->raw_vi1[1], s->raw_vi1[2], s->raw_vi1[3],
        s->raw_vi1[4], s->raw_vi1[5], s->raw_vi1[6],
        s->raw_trip_tot[0], s->raw_trip_tot[1], s->raw_trip_tot[2],
        s->raw_trip_tot[3], s->raw_trip_tot[4], s->raw_trip_tot[5],
        s->raw_sys[0], s->raw_sys[1]);
    if (n <= 0 || (size_t)n >= cap) return -1;
    hk_vehicle_append_hex(buf, cap, s->raw_batt, sizeof(s->raw_batt));
    strncat(buf, "\nraw_vi2(24B)  : ", cap - strlen(buf) - 1);
    hk_vehicle_append_hex(buf, cap, s->raw_vi2, sizeof(s->raw_vi2));
    strncat(buf, "\nraw_vi3(20B)  : ", cap - strlen(buf) - 1);
    hk_vehicle_append_hex(buf, cap, s->raw_vi3, sizeof(s->raw_vi3));
    strncat(buf, "\nraw_lamp(16B) : ", cap - strlen(buf) - 1);
    hk_vehicle_append_hex(buf, cap, (const uint8_t *)s->raw_lamp, sizeof(s->raw_lamp));
    strncat(buf, "\nraw_tire(40B) : ", cap - strlen(buf) - 1);
    hk_vehicle_append_hex(buf, cap, s->raw_tire, sizeof(s->raw_tire));
    strncat(buf, "\n", cap - strlen(buf) - 1);
    return (int)strlen(buf);
}


/* -------------------------------------------------------------------------
 * Shared ECU calibration contract (Runtime Collector <-> Purser).
 * yaffs2 basenames must stay <= 15 chars; never call fsync().
 * ------------------------------------------------------------------------- */
#define HK_VCAL_NAND_PATH "/media/flash/userdata/harukaze/veh_cal.cfg"
#define HK_VCAL_NAND_TMP  "/media/flash/userdata/harukaze/.vcal.tmp"
#define HK_VCAL_SHM_PATH  "/tmp/hk-vcal.bin"
#define HK_VCAL_SHM_TMP   "/tmp/.vcal.tmp"
#define HK_VCAL_MAGIC     0x4c414356u /* 'VCAL' */

enum HkEcuCalPreset : uint8_t {
    HK_CAL_APT_DUAL   = 0, /* default: APT dual-segment full-range calibration (v26 low + 16.57 kW high) */
    HK_CAL_APT_LINEAR = 1, /* APT linear single gain (v26 0.25677748x) */
    HK_CAL_STOCK_1X   = 2, /* factory passthrough (1.000x) */
    HK_CAL_CUSTOM     = 3  /* user custom values */
};

enum HkCurrSourceMode : uint8_t {
    HK_CURR_AUTO_PV  = 0, /* default: auto P/V reverse-estimate when |I|<0.3 A and power present */
    HK_CURR_FORCE_PV = 1, /* always compute bus current from P_cal / V */
    HK_CURR_BUS_ONLY = 2  /* use raw bus current only */
};

struct HkEcuCalConfig {
    uint32_t magic;             /* HK_VCAL_MAGIC */
    uint32_t update_seq;        /* increments on every save */
    uint32_t reset_trip_seq;    /* increment notifies Collector to clear trip accumulation/peaks */
    uint8_t  preset;            /* HkEcuCalPreset */
    uint8_t  curr_mode;         /* HkCurrSourceMode */
    uint16_t reserved;
    float    pwr_gain_low;      /* 0.050 .. 3.000, default 0.25677748f */
    float    pwr_knee_kw;       /* 0.0 .. 80.0 (raw kW, 0 disables dual segment), default 11.0f */
    float    pwr_gain_high;     /* 0.050 .. 3.000, default 0.339230f */
    float    regen_gain;        /* 0.050 .. 3.000, default 0.25677748f */
    float    pwr_zero_offset_w; /* -2000 .. +2000 W added to raw power, default -80.0f */
    float    pwr_deadzone_w;    /* 0 .. 300 W post-calibration deadzone, default 35.0f */
    float    volt_scale;        /* 0.500 .. 2.000, default 1.000f */
    float    speed_scale;       /* 0.500 .. 1.500, default 1.000f */
};

static inline float hk_ecu_clampf(float v, float lo, float hi)
{
    if (!(v == v)) return lo; /* NaN */
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline void hk_ecu_cal_apply_preset(HkEcuCalConfig *c, uint8_t preset)
{
    if (!c) return;
    if (c->magic != HK_VCAL_MAGIC) {
        c->magic = HK_VCAL_MAGIC;
        c->update_seq = 0u;
        c->reset_trip_seq = 0u;
    }
    if (preset == HK_CAL_STOCK_1X) {
        c->preset = HK_CAL_STOCK_1X;
        c->curr_mode = HK_CURR_AUTO_PV;
        c->pwr_gain_low = 1.000f;
        c->pwr_knee_kw = 0.0f;
        c->pwr_gain_high = 1.000f;
        c->regen_gain = 1.000f;
        c->pwr_zero_offset_w = 0.0f;
        c->pwr_deadzone_w = 15.0f;
        c->volt_scale = 1.000f;
        c->speed_scale = 1.000f;
        return;
    }
    if (preset == HK_CAL_APT_LINEAR) {
        c->preset = HK_CAL_APT_LINEAR;
        c->curr_mode = HK_CURR_AUTO_PV;
        c->pwr_gain_low = 0.25677748f;
        c->pwr_knee_kw = 0.0f;
        c->pwr_gain_high = 0.25677748f;
        c->regen_gain = 0.25677748f;
        c->pwr_zero_offset_w = -80.0f;
        c->pwr_deadzone_w = 35.0f;
        c->volt_scale = 1.000f;
        c->speed_scale = 1.000f;
        return;
    }
    if (preset == HK_CAL_APT_DUAL) {
        c->preset = HK_CAL_APT_DUAL;
        c->curr_mode = HK_CURR_AUTO_PV;
        c->pwr_gain_low = 0.25677748f;
        c->pwr_knee_kw = 11.0f;
        c->pwr_gain_high = 0.339230f;
        c->regen_gain = 0.25677748f;
        c->pwr_zero_offset_w = -80.0f;
        c->pwr_deadzone_w = 35.0f;
        c->volt_scale = 1.000f;
        c->speed_scale = 1.000f;
        return;
    }
    c->preset = HK_CAL_CUSTOM;
}

static inline float hk_ecu_cal_compute_power_w(const HkEcuCalConfig *c, float raw_power_w,
                                               uint8_t gear, float speed_kmh, bool charging)
{
    if (!c) return raw_power_w;
    /* P gear, parked and not charging: suppress ghost power integration. */
    if (gear == 0u && speed_kmh < 0.2f && !charging) return 0.0f;
    float p = raw_power_w + c->pwr_zero_offset_w;
    if (p >= 0.0f) {
        const float knee_w = c->pwr_knee_kw * 1000.0f;
        if (knee_w > 100.0f && p > knee_w) {
            p = knee_w * c->pwr_gain_low + (p - knee_w) * c->pwr_gain_high;
        } else {
            p = p * c->pwr_gain_low;
        }
    }
    if (p < 0.0f) p = p * c->regen_gain;
    if (fabsf(p) <= c->pwr_deadzone_w) return 0.0f;
    return p;
}

static inline float hk_ecu_cal_compute_current_a(const HkEcuCalConfig *c, float raw_curr_a,
                                                 float cal_power_w, float cal_volt_v,
                                                 bool *estimated_out)
{
    if (estimated_out) *estimated_out = false;
    if (!c) return raw_curr_a;
    if (c->curr_mode == HK_CURR_BUS_ONLY) {
        return raw_curr_a;
    }
    if (c->curr_mode == HK_CURR_FORCE_PV) {
        if (estimated_out) *estimated_out = true;
        return (cal_volt_v > 20.0f) ? (cal_power_w / cal_volt_v) : 0.0f;
    }
    if (fabsf(raw_curr_a) < 0.3f && cal_volt_v > 20.0f && fabsf(cal_power_w) > 15.0f) {
        if (estimated_out) *estimated_out = true;
        return cal_power_w / cal_volt_v;
    }
    return raw_curr_a;
}

/* tmp file + rename; deliberately NO fsync/sync (kernel write-back protects NAND life). */
static inline bool hk_ecu_write_atomic_raw(const char *tmp_path, const char *dst_path,
                                           const void *data, size_t len, bool ensure_dir)
{
    if (!tmp_path || !dst_path || (!data && len)) return false;
    if (ensure_dir) {
        if (::access(HK_VEHICLE_DIR_PATH, W_OK) != 0) {
            ::mkdir(HK_VEHICLE_DIR_PATH, 0755);
            if (::access(HK_VEHICLE_DIR_PATH, W_OK) != 0) return false;
        }
    }
    const int fd = ::open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    const uint8_t *p = static_cast<const uint8_t *>(data);
    size_t left = len;
    bool ok = true;
    while (left > 0) {
        const ssize_t n = ::write(fd, p, left);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            ok = false;
            break;
        }
        p += n;
        left -= static_cast<size_t>(n);
    }
    ::close(fd);
    if (!ok) {
        ::unlink(tmp_path);
        return false;
    }
    if (::rename(tmp_path, dst_path) != 0) {
        ::unlink(tmp_path);
        return false;
    }
    return true;
}

static inline bool hk_ecu_cal_write_shm(const HkEcuCalConfig *c)
{
    if (!c) return false;
    HkEcuCalConfig copy = *c;
    copy.magic = HK_VCAL_MAGIC;
    return hk_ecu_write_atomic_raw(HK_VCAL_SHM_TMP, HK_VCAL_SHM_PATH,
                                   &copy, sizeof(copy), false);
}

static inline int hk_ecu_cal_format_text(const HkEcuCalConfig *c, char *buf, size_t cap)
{
    if (!c || !buf || cap < 128) return -1;
    const int n = snprintf(
        buf, cap,
        "magic=0x%08x\n"
        "update_seq=%u\n"
        "reset_trip_seq=%u\n"
        "preset=%u\n"
        "curr_mode=%u\n"
        "pwr_gain_low=%.8g\n"
        "pwr_knee_kw=%.8g\n"
        "pwr_gain_high=%.8g\n"
        "regen_gain=%.8g\n"
        "pwr_zero_offset_w=%.8g\n"
        "pwr_deadzone_w=%.8g\n"
        "volt_scale=%.8g\n"
        "speed_scale=%.8g\n",
        (unsigned)c->magic, (unsigned)c->update_seq, (unsigned)c->reset_trip_seq,
        (unsigned)c->preset, (unsigned)c->curr_mode,
        (double)c->pwr_gain_low, (double)c->pwr_knee_kw, (double)c->pwr_gain_high,
        (double)c->regen_gain, (double)c->pwr_zero_offset_w, (double)c->pwr_deadzone_w,
        (double)c->volt_scale, (double)c->speed_scale);
    if (n <= 0 || static_cast<size_t>(n) >= cap) return -1;
    return n;
}

static inline bool hk_ecu_cal_save_all(const HkEcuCalConfig *c)
{
    if (!c) return false;
    HkEcuCalConfig copy = *c;
    copy.magic = HK_VCAL_MAGIC;
    char text[512];
    const int len = hk_ecu_cal_format_text(&copy, text, sizeof(text));
    bool ok_text = false;
    if (len > 0) {
        ok_text = hk_ecu_write_atomic_raw(HK_VCAL_NAND_TMP, HK_VCAL_NAND_PATH,
                                          text, static_cast<size_t>(len), true);
    }
    const bool ok_shm = hk_ecu_cal_write_shm(&copy);
    return ok_text && ok_shm;
}

static inline void hk_ecu_cal_sanitize(HkEcuCalConfig *c)
{
    if (!c) return;
    c->magic = HK_VCAL_MAGIC;
    if (c->preset > HK_CAL_CUSTOM) c->preset = HK_CAL_APT_DUAL;
    if (c->curr_mode > HK_CURR_BUS_ONLY) c->curr_mode = HK_CURR_AUTO_PV;
    c->pwr_gain_low = hk_ecu_clampf(c->pwr_gain_low, 0.050f, 3.000f);
    c->pwr_knee_kw = hk_ecu_clampf(c->pwr_knee_kw, 0.0f, 80.0f);
    c->pwr_gain_high = hk_ecu_clampf(c->pwr_gain_high, 0.050f, 3.000f);
    c->regen_gain = hk_ecu_clampf(c->regen_gain, 0.050f, 3.000f);
    c->pwr_zero_offset_w = hk_ecu_clampf(c->pwr_zero_offset_w, -2000.0f, 2000.0f);
    c->pwr_deadzone_w = hk_ecu_clampf(c->pwr_deadzone_w, 0.0f, 300.0f);
    c->volt_scale = hk_ecu_clampf(c->volt_scale, 0.500f, 2.000f);
    c->speed_scale = hk_ecu_clampf(c->speed_scale, 0.500f, 1.500f);
}

static inline bool hk_ecu_cal_load_nand(HkEcuCalConfig *c)
{
    if (!c) return false;
    HkEcuCalConfig out;
    hk_ecu_cal_apply_preset(&out, HK_CAL_APT_DUAL);
    bool loaded = false;
    const int fd = ::open(HK_VCAL_NAND_PATH, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        char buf[1024];
        const ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
        ::close(fd);
        if (n > 0) {
            buf[n] = '\0';
            bool magic_ok = false;
            bool parse_ok = true;
            char *line = buf;
            while (*line) {
                char *nl = strchr(line, '\n');
                if (nl) *nl = '\0';
                char *cr = strchr(line, '\r');
                if (cr) *cr = '\0';
                char *eq = strchr(line, '=');
                if (eq) {
                    *eq = '\0';
                    const char *key = line;
                    const char *val = eq + 1;
                    if (strcmp(key, "magic") == 0) {
                        const unsigned long v = strtoul(val, nullptr, 0);
                        magic_ok = (static_cast<uint32_t>(v) == HK_VCAL_MAGIC);
                    } else if (strcmp(key, "update_seq") == 0) {
                        out.update_seq = static_cast<uint32_t>(strtoul(val, nullptr, 0));
                    } else if (strcmp(key, "reset_trip_seq") == 0) {
                        out.reset_trip_seq = static_cast<uint32_t>(strtoul(val, nullptr, 0));
                    } else if (strcmp(key, "preset") == 0) {
                        out.preset = static_cast<uint8_t>(strtoul(val, nullptr, 0));
                    } else if (strcmp(key, "curr_mode") == 0) {
                        out.curr_mode = static_cast<uint8_t>(strtoul(val, nullptr, 0));
                    } else if (strcmp(key, "pwr_gain_low") == 0) {
                        out.pwr_gain_low = static_cast<float>(strtod(val, nullptr));
                    } else if (strcmp(key, "pwr_knee_kw") == 0) {
                        out.pwr_knee_kw = static_cast<float>(strtod(val, nullptr));
                    } else if (strcmp(key, "pwr_gain_high") == 0) {
                        out.pwr_gain_high = static_cast<float>(strtod(val, nullptr));
                    } else if (strcmp(key, "regen_gain") == 0) {
                        out.regen_gain = static_cast<float>(strtod(val, nullptr));
                    } else if (strcmp(key, "pwr_zero_offset_w") == 0) {
                        out.pwr_zero_offset_w = static_cast<float>(strtod(val, nullptr));
                    } else if (strcmp(key, "pwr_deadzone_w") == 0) {
                        out.pwr_deadzone_w = static_cast<float>(strtod(val, nullptr));
                    } else if (strcmp(key, "volt_scale") == 0) {
                        out.volt_scale = static_cast<float>(strtod(val, nullptr));
                    } else if (strcmp(key, "speed_scale") == 0) {
                        out.speed_scale = static_cast<float>(strtod(val, nullptr));
                    }
                }
                if (!nl) break;
                line = nl + 1;
            }
            if (magic_ok && parse_ok) {
                hk_ecu_cal_sanitize(&out);
                loaded = true;
            }
        }
    }
    if (!loaded) {
        hk_ecu_cal_apply_preset(&out, HK_CAL_APT_DUAL);
    }
    hk_ecu_cal_sanitize(&out);
    *c = out;
    hk_ecu_cal_write_shm(c);
    return loaded;
}

static inline bool hk_ecu_cal_load_shm(HkEcuCalConfig *c)
{
    if (!c) return false;
    const int fd = ::open(HK_VCAL_SHM_PATH, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    HkEcuCalConfig in;
    bool ok = false;
    size_t got = 0;
    uint8_t *dst = reinterpret_cast<uint8_t *>(&in);
    while (got < sizeof(in)) {
        const ssize_t n = ::read(fd, dst + got, sizeof(in) - got);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        got += static_cast<size_t>(n);
    }
    ::close(fd);
    if (got == sizeof(in) && in.magic == HK_VCAL_MAGIC) {
        hk_ecu_cal_sanitize(&in);
        *c = in;
        ok = true;
    }
    return ok;
}

/* tmp file + rename; deliberately NO fsync/sync (kernel write-back protects NAND life). */
static inline bool hk_vehicle_write_txt_atomic(const HkVehicleShm *s)
{
    if (!s) return false;
    if (::access(HK_VEHICLE_DIR_PATH, W_OK) != 0) {
        ::mkdir(HK_VEHICLE_DIR_PATH, 0755);
        if (::access(HK_VEHICLE_DIR_PATH, W_OK) != 0) return false;
    }
    char buf[1792];
    const int len = hk_vehicle_format_txt(s, buf, sizeof(buf));
    if (len <= 0) return false;
    const int fd = ::open(HK_VEHICLE_TMP_PATH, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    const bool ok = (::write(fd, buf, (size_t)len) == (ssize_t)len);
    ::close(fd);
    if (!ok) return false;
    return ::rename(HK_VEHICLE_TMP_PATH, HK_VEHICLE_TXT_PATH) == 0;
}

#endif /* HK_VEHICLE_SHM_H */