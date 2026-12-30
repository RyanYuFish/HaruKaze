#ifndef HK_TELEMETRY_H
#define HK_TELEMETRY_H

/*
 * HaruKaze Unified Read-Only Telemetry Aggregator (Zero-Qt, C++11)
 *
 * Consumes ALL pre-reserved SHM contracts without ever touching /sys/qmi8658
 * or contending with Launcher hardware buses:
 *   1. /tmp/hk-vehicle.shm  (HkVehicleShm, prefix-length compatible seqlock read)
 *   2. /tmp/hk-purser.shm   (PurserShm, optional BLE ECU/BMS high-precision fusion)
 *
 * Naming follows zeewho-labs/themes dotted paths so declarative layout.json
 * primitives can bind directly to any metric.
 */

#include "hk_vehicle_shm.h"
#include "hk_bridge_shm.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace hk_telem {

/* Mirror of PurserShm layout (apps/purser/include/purser_ipc.hpp, schema v6)
 * so runtime has zero build-time coupling to Purser app sources. */
static const uint32_t kPurserMagic       = 0x5053484du; /* 'PSHM' */
static const int      kPurserMaxDevices  = 32;
static const int      kPurserMaxBmsCells = 24;
static const char    *kPurserShmPath     = "/tmp/hk-purser.shm";

struct PurserShmDevice {
    uint32_t device_id;
    char     name[48];
    char     brand[64];
    char     kind[16];
    char     profile_id[32];
    char     addr[32];
    uint8_t  addr_type;
    uint8_t  match_score;
    uint8_t  conn_state;
    uint8_t  reserved;
};

struct PurserShmEcu {
    uint8_t  connected;
    uint8_t  connecting;
    uint8_t  signal_timeout;
    uint8_t  reserved;
    uint32_t device_id;
    uint32_t rx_frames;
    uint64_t last_rx_ms;
    char     device_name[48];
    char     profile_label[64];
    double   trip_efficiency_wh_km;
    double   bus_current_a;
    double   trip_distance_km;
    double   max_speed_kmh;
    double   voltage_v;
    double   power_kw;
    double   avg_speed_kmh;
    double   trip_energy_wh;
    double   regen_energy_wh;
    double   max_bus_current_a;
    double   total_distance_km;
    double   total_efficiency_wh_km;
    int32_t  soc_pct;
    double   est_range_km;
    double   max_power_kw;
    double   total_energy_wh;
    double   speed_kmh;
    double   phase_current_a;
    double   max_phase_current_a;
    double   controller_temp_c;
    double   motor_temp_c;
    double   rpm;
    double   throttle_v;
    double   brake_v;
    uint16_t fault_bits;
    uint8_t  phase_current_valid;
    uint8_t  temp_valid;
};

struct PurserShmBms {
    uint8_t  connected;
    uint8_t  connecting;
    uint8_t  available;
    uint8_t  signal_timeout;
    uint32_t device_id;
    uint32_t rx_frames;
    uint64_t last_rx_ms;
    char     device_name[48];
    char     profile_label[64];
    double   pack_voltage_v;
    double   current_a;
    double   power_kw;
    double   remaining_capacity_ah;
    double   rated_capacity_ah;
    int32_t  cycle_count;
    double   temperature_c;
    double   current_delta_a;
    double   max_dynamic_delta_a;
    double   cell_diff_v;
    double   max_cell_diff_v;
    double   cell_avg_v;
    int32_t  soc_pct;
    int32_t  string_count;
    int32_t  cell_count;
    uint8_t  power_valid;
    uint8_t  cell_diff_valid;
    uint8_t  max_cell_diff_valid;
    uint8_t  cell_avg_valid;
    double   cell_voltage_v[kPurserMaxBmsCells];
};

struct PurserShmView {
    uint32_t magic;
    uint32_t version;
    volatile uint32_t seq;
    int32_t  daemon_pid;
    uint8_t  daemon_alive;
    uint8_t  scanning;
    uint8_t  logging_enabled;
    uint8_t  debug_capture_active;
    uint16_t debug_capture_rem_s;
    uint16_t reserved2;
    uint32_t debug_capture_lines;
    int32_t  scan_events;
    int32_t  unique_devices;
    int32_t  matched_devices;
    int32_t  device_count;
    char     status_text[64];
    char     exec_path[128];
    char     saved_ecu_name[48];
    char     saved_bms_name[48];
    uint8_t  user_disconnected;
    uint8_t  auto_reconnecting;
    uint8_t  auto_timeout;
    uint8_t  goc_debug_enabled;
    PurserShmDevice devices[kPurserMaxDevices];
    PurserShmEcu    ecu;
    PurserShmBms    bms;
};

enum ValidBits : uint32_t {
    HAS_VEHICLE       = 1u << 0,
    HAS_MOTOR_TEMP    = 1u << 1,
    HAS_CTRL_TEMP     = 1u << 2,
    HAS_PACK_TEMP     = 1u << 3,
    HAS_FRONT_TIRE    = 1u << 4,
    HAS_REAR_TIRE     = 1u << 5,
    HAS_IMU_ONLINE    = 1u << 6,
    HAS_IMU_CAL       = 1u << 7,
    HAS_PURSER_ECU    = 1u << 8,
    HAS_PURSER_BMS    = 1u << 9,
    HAS_CELL_STATS    = 1u << 10,
    HAS_AE7_OBD_BMS   = 1u << 11,
    HAS_WAVEFORM_RING = 1u << 12
};

struct GTrailPoint {
    float lon_g;
    float lat_g;
};

struct Snapshot {
    bool     vehicle_online;
    bool     is_ae7;
    uint64_t mono_ms;
    uint32_t sample_count;
    uint32_t flags;          /* HK_VFLAG_* */
    uint32_t valid_mask;     /* enum ValidBits */

    /* Drive & powertrain */
    float    speed_kmh;
    float    power_w;        /* + discharge, - regen/charge */
    float    power_kw;
    int32_t  rpm;
    int32_t  throttle_raw;
    uint8_t  gear;           /* 0=P, 1=H, 2=D, 3=R */
    uint8_t  ride_mode;      /* 0=ECO, 1=SPORT/STREET, 2=STREET, 3=ASSIST */
    uint8_t  bike_type;
    uint8_t  battery_type;
    uint16_t pos_angle_raw;
    uint16_t charge_guard_hits;

    /* Lamps / vehicle status */
    bool     ready;
    bool     riding;
    bool     cruise;
    bool     auto_hold;
    bool     side_stand;
    bool     charging;
    bool     regen_active;
    bool     tcs_active;
    bool     abs_fault;
    bool     curr_estimated;
    bool     turn_left;
    bool     turn_right;
    bool     high_beam;
    bool     low_beam;

    /* Battery & thermals (with Purser BLE high-precision fusion when online) */
    float    pack_voltage_v;
    float    pack_current_a;
    float    soc_pct;
    float    est_range_km;
    float    odo_km;
    float    batt_12v_v;
    float    motor_temp_c;
    float    ctrl_temp_c;
    float    pack_temp_c;
    float    phase_current_a;

    /* Purser BMS / AE7 OBD cell stats */
    float    cell_max_v;
    float    cell_min_v;
    float    vdiff_mv;
    int32_t  cycle_count;
    float    remaining_cap_ah;
    float    soh_pct;

    /* Session integration */
    float    max_speed_kmh;
    float    avg_speed_kmh;
    float    max_power_kw;
    float    max_bus_current_a;
    double   trip_distance_km;
    double   trip_energy_wh;
    double   regen_energy_wh;
    float    trip_wh_per_km;

    /* Multi-source IMU & derived G-force/lean peaks */
    bool     imu_online;
    bool     imu_calibrated;
    float    imu_roll_deg;        /* left negative, right positive */
    float    imu_pitch_deg;
    float    imu_lon_g;
    float    imu_lat_g;
    float    imu_max_lean_deg;
    float    combined_g;
    float    peak_g;
    float    max_left_lean_deg;   /* positive magnitude of left lean */
    float    max_right_lean_deg;  /* positive magnitude of right lean */
    int32_t  imu_raw[6];
    char     imu_source[32];
    GTrailPoint g_trail[8];       /* newest at index 0 .. oldest at index g_trail_len-1 */
    uint8_t  g_trail_len;

    /* TPMS */
    uint16_t front_tire_kpa;
    uint16_t rear_tire_kpa;
    float    front_tire_bar;
    float    rear_tire_bar;
    int16_t  front_tire_c;
    int16_t  rear_tire_c;

    /* 60s 2 Hz ring buffer */
    uint16_t ring_head;
    uint16_t ring_count;
    int16_t  power_ring_10w[HK_VEHICLE_RING_LEN];
    uint16_t speed_ring_10x[HK_VEHICLE_RING_LEN];

    /* Native TripInfo_2 (today stats from MCUCOMModule::mcucom_get_TripInfo_2, with session fallback) */
    uint8_t  has_trip2;
    float    today_dist_km;
    float    today_avg_wh_km;
    uint16_t today_time_h;
    uint8_t  today_time_m;
    double   session_drive_sec;

    /* Active DashTheme01 toolbar tab state (12=Home, 9/10=Music, 3=Phone, 4/8=CallLog, 1/2=Cast, 13=Settings, 14=HaruKaze) */
    uint8_t  home_toolbar_state;
    uint8_t  home_info_group;     /* 0=trip/odo, 1=today, 2=tire */
    uint8_t  music_playing;
    uint8_t  phone_connected;
    uint8_t  cast_connected;
    uint8_t  home_charge_widget;  /* 1 when native ChargeWidget is visible */
    uint8_t  home_lang_en;        /* 0=zh, 1=en (detected from live QTranslator) */
    uint8_t  tire_unit;           /* 1=bar, 2=kPa (default), 3=psi */
    uint8_t  temp_f;              /* 0=C, 1=F */
    float    charge_power_w;      /* native charger power W (NowChargerData / power_w / V*I) */
    uint16_t charge_remain_min;   /* native vehicle_info3.charging_time (minutes; 0=unavailable) */
    uint8_t  has_charge_remain;   /* 1 when charge_remain_min is valid */
    char     music_title[96];
    char     music_artist[64];
    uint32_t music_cur_s;
    uint32_t music_tot_s;
    uint8_t  music_has_time;
    char     cruise_str[16];
    char     today_trip_str[24];
    char     today_energy_str[24];
    char     today_avg_str[24];
    char     today_time_str[24];
    char     trip1_str[24];
    char     odo_str[24];

    /* Lightweight in-process system resource metrics (sampled at 0.5 Hz, optional) */
    uint8_t  sys_valid;
    float    sys_cpu_pct;
    float    sys_mem_pct;
    float    sys_rss_mb;
};

static inline const char *homeTabName(uint8_t tb)
{
    switch (tb) {
        case 1:
        case 2:  return "cast";
        case 3:  return "phone";
        case 4:
        case 8:  return "call_log";
        case 5:
        case 6:
        case 7:  return "call";
        case 9:
        case 10: return "music";
        case 12: return "home";
        case 13: return "settings";
        case 14: return "harukaze";
        default: return "home";
    }
}

static inline const char *homeTabLabel(uint8_t tb)
{
    switch (tb) {
        case 1:
        case 2:  return "\xE6\x8A\x95\xE5\xB1\x8F";         /* 投屏 */
        case 3:  return "\xE9\x80\x9A\xE8\xAF\x9D";         /* 通话 */
        case 4:
        case 8:  return "\xE9\x80\x9A\xE8\xAF\x9D\xE8\xAE\xB0\xE5\xBD\x95"; /* 通话记录 */
        case 5:
        case 6:
        case 7:  return "\xE9\x80\x9A\xE8\xAF\x9D\xE4\xB8\xAD"; /* 通话中 */
        case 9:
        case 10: return "\xE9\x9F\xB3\xE4\xB9\x90";         /* 音乐 */
        case 12: return "\xE4\xB8\xBB\xE9\xA1\xB5";         /* 主页 */
        case 13: return "\xE8\xAE\xBE\xE7\xBD\xAE";         /* 设置 */
        case 14: return "HaruKaze";
        default: return "\xE4\xB8\xBB\xE9\xA1\xB5";
    }
}

static inline const char *homeInfoGroupName(uint8_t g)
{
    switch (g % 3u) {
        case 1:  return "today";
        case 2:  return "tire";
        default: return "trip";
    }
}

static inline bool isTempValid(float t)
{
    return std::isfinite(t) && (t > -38.0f) && (t < 210.0f);
}

static inline const char *gearLabel(uint8_t gear)
{
    static const char *kGears[4] = { "P", "H", "D", "R" };
    return kGears[gear & 3u];
}

static inline const char *rideModeLabel(uint8_t mode)
{
    switch (mode & 3u) {
        case 0: return "ECO";
        case 1: return "SPORT";
        case 2: return "STREET";
        case 3: return "ASSIST";
        default: return "ECO";
    }
}

class Reader
{
public:
    Reader(const char *vehPath = HK_VEHICLE_SHM_PATH,
           const char *purserPath = kPurserShmPath,
           const char *imuDiagPath = "/tmp/hk-imu-diag.txt",
           const char *homeCtxPath = HK_HOME_CTX_SHM_PATH)
        : vehPath_(vehPath ? vehPath : HK_VEHICLE_SHM_PATH),
          purserPath_(purserPath ? purserPath : kPurserShmPath),
          imuDiagPath_(imuDiagPath ? imuDiagPath : "/tmp/hk-imu-diag.txt"),
          homeCtxPath_(homeCtxPath ? homeCtxPath : HK_HOME_CTX_SHM_PATH)
    {
        std::memset(trailRing_, 0, sizeof(trailRing_));
        std::memset(imuSrc_, 0, sizeof(imuSrc_));
    }

    ~Reader()
    {
        unmapVehicle();
        unmapPurser();
        unmapHomeCtx();
    }

    void resetPeaks()
    {
        maxLeftLean_ = 0.0f;
        maxRightLean_ = 0.0f;
        peakG_ = 0.0f;
        trailHead_ = 0;
        trailCount_ = 0;
        sessionDriveSec_ = 0.0;
        lastDrivePollMs_ = 0;
        std::memset(trailRing_, 0, sizeof(trailRing_));
    }

    /* Prefix-compatible seqlock read into `out`. Never refuses an older/shorter SHM file. */
    bool poll(Snapshot &out, uint64_t nowMs = 0)
    {
        if (nowMs == 0) nowMs = hk_monotonic_ms();
        std::memset(&out, 0, sizeof(out));

        HkVehicleShm veh;
        std::memset(&veh, 0, sizeof(veh));
        const bool haveVeh = readVehiclePrefix(veh, nowMs);

        if (haveVeh) {
            out.vehicle_online    = true;
            out.is_ae7            = (veh.flags & HK_VFLAG_PLATFORM_AE7) != 0u;
            out.mono_ms           = veh.mono_ms;
            out.sample_count      = veh.sample_count;
            out.flags             = veh.flags;
            out.valid_mask       |= HAS_VEHICLE;

            out.speed_kmh         = std::isfinite(veh.speed_kmh) ? veh.speed_kmh : 0.0f;
            out.power_w           = std::isfinite(veh.power_w) ? veh.power_w : 0.0f;
            out.power_kw          = out.power_w * 0.001f;
            out.rpm               = veh.rpm;
            out.throttle_raw      = veh.throttle_raw;
            out.gear              = veh.gear & 3u;
            out.ride_mode         = veh.ride_mode;
            out.bike_type         = veh.bike_type;
            out.battery_type      = veh.battery_type;
            out.pos_angle_raw     = veh.pos_angle_raw;
            out.charge_guard_hits = veh.charge_guard_hits;
            out.home_toolbar_state = veh.reserved[0] ? veh.reserved[0] : 12u;
            out.home_info_group    = veh.reserved[1] % 3u;

            out.ready             = (veh.flags & HK_VFLAG_READY) != 0u;
            out.riding            = (veh.flags & HK_VFLAG_RIDING) != 0u;
            out.cruise            = (veh.flags & HK_VFLAG_CRUISE) != 0u;
            out.auto_hold         = (veh.flags & HK_VFLAG_AUTO_HOLD) != 0u;
            out.side_stand        = (veh.flags & HK_VFLAG_SIDE_STAND) != 0u;
            out.charging          = (veh.flags & HK_VFLAG_CHARGING) != 0u;
            out.regen_active      = (veh.flags & HK_VFLAG_REGEN_ACTIVE) != 0u;
            out.tcs_active        = (veh.flags & HK_VFLAG_TCS_ACTIVE) != 0u;
            out.abs_fault         = (veh.flags & HK_VFLAG_ABS_FAULT) != 0u;
            out.curr_estimated    = (veh.flags & HK_VFLAG_CURR_ESTIMATED) != 0u;

            /* Native charging time (vehicle_info3.charging_time @ raw_vi3[15..16], 0x3FF=invalid) */
            {
                uint16_t rawChgMin = 0u;
                std::memcpy(&rawChgMin, &veh.raw_vi3[15], 2);
                if (rawChgMin > 0u && rawChgMin != 0x03FFu && rawChgMin != 0xFFFFu && rawChgMin <= 2400u) {
                    out.charge_remain_min = rawChgMin;
                    out.has_charge_remain = 1u;
                }
                const bool isAe7Plat = (veh.flags & HK_VFLAG_PLATFORM_AE7) != 0u;
                uint16_t rawChgPwr = 0u;
                std::memcpy(&rawChgPwr, &veh.raw_charger[6], 2);
                float chgW = 0.0f;
                if (rawChgPwr != 0u && rawChgPwr != 0xFFFFu) {
                    if (isAe7Plat || veh.bike_type == 0x1Bu) {
                        if (rawChgPwr <= 20000u) chgW = static_cast<float>(rawChgPwr);
                    } else if (rawChgPwr > 30000u && rawChgPwr <= 50000u) {
                        chgW = static_cast<float>(rawChgPwr - 30000u);
                    }
                }
                out.charge_power_w = chgW;
            }

            const uint8_t *lb = reinterpret_cast<const uint8_t *>(veh.raw_lamp);
            out.turn_left  = (lb[0] & 0x03u) != 0u;
            out.turn_right = (lb[0] & 0x0Cu) != 0u;
            out.low_beam   = (lb[2] & 0x03u) != 0u;
            out.high_beam  = (lb[2] & 0x0Cu) != 0u;

            out.pack_voltage_v    = std::isfinite(veh.pack_voltage_v) ? veh.pack_voltage_v : 0.0f;
            out.pack_current_a    = std::isfinite(veh.pack_current_a) ? veh.pack_current_a : 0.0f;
            out.soc_pct           = static_cast<float>(veh.soc_pct);
            out.est_range_km      = std::isfinite(veh.est_range_km) ? veh.est_range_km : 0.0f;
            out.odo_km            = std::isfinite(veh.odo_km) ? veh.odo_km : 0.0f;
            out.batt_12v_v        = std::isfinite(veh.batt_12v_v) ? veh.batt_12v_v : 0.0f;

            /* Temperature sentinel sanitization (<= -38 C or >= 210 C rejected).
             * On AE5i, legacy vi1[5..6] coolant field (raw - 48) is rejected even if
             * an older collector mistakenly set valid_mask bit 1. */
            const bool maskKnown = (veh.flags & HK_VFLAG_TEMP_VALID_MASK) != 0u;
            const float mt = static_cast<float>(veh.motor_temp_c);
            const float ct = static_cast<float>(veh.ctrl_temp_c);
            const float pt = static_cast<float>(veh.pack_temp_c);
            if ((!maskKnown || (veh.valid_mask & 1u)) && isTempValid(mt) && (veh.motor_temp_c != 0 || (veh.valid_mask & 1u))) {
                out.motor_temp_c = mt;
                out.valid_mask |= HAS_MOTOR_TEMP;
            }
            if (out.is_ae7 && (!maskKnown || (veh.valid_mask & 2u)) && isTempValid(ct) && (veh.ctrl_temp_c != 0 || (veh.valid_mask & 2u))) {
                out.ctrl_temp_c = ct;
                out.valid_mask |= HAS_CTRL_TEMP;
            }
            if ((!maskKnown || (veh.valid_mask & 4u)) && isTempValid(pt) && (veh.pack_temp_c != 0 || (veh.valid_mask & 4u))) {
                out.pack_temp_c = pt;
                out.valid_mask |= HAS_PACK_TEMP;
            }

            /* AE7 PROP_VI2 OBD BMS extension (raw_vi2[23] bit7 valid marker). */
            if (out.is_ae7 && (veh.raw_vi2[23] & 0x80u) != 0u) {
                uint16_t umax_mv = 0, umin_mv = 0;
                std::memcpy(&umax_mv, &veh.raw_vi2[15], 2);
                std::memcpy(&umin_mv, &veh.raw_vi2[17], 2);
                if (umax_mv >= 2000u && umax_mv <= 5000u && umin_mv >= 2000u && umin_mv <= umax_mv) {
                    out.cell_max_v = static_cast<float>(umax_mv) * 0.001f;
                    out.cell_min_v = static_cast<float>(umin_mv) * 0.001f;
                    out.vdiff_mv   = static_cast<float>(umax_mv - umin_mv);
                    out.valid_mask |= HAS_AE7_OBD_BMS | HAS_CELL_STATS;
                }
                if (veh.raw_vi2[20] > 0u && veh.raw_vi2[20] <= 100u) {
                    out.soh_pct = static_cast<float>(veh.raw_vi2[20]);
                }
            }

            /* Session integration */
            out.max_speed_kmh     = veh.max_speed_kmh;
            out.avg_speed_kmh     = veh.avg_speed_kmh;
            out.max_power_kw      = veh.max_power_kw;
            out.max_bus_current_a = veh.max_bus_current_a;
            out.trip_distance_km  = veh.trip_distance_km;
            out.trip_energy_wh    = veh.trip_energy_wh;
            out.regen_energy_wh   = veh.regen_energy_wh;
            out.trip_wh_per_km    = veh.trip_wh_per_km;

            /* Native TripInfo_2 (raw_trip2[0]=0.1km, [2]=0.1Wh/km, [4]=hr, [5]=min) */
            if (veh.raw_trip2[0] > 0 && veh.raw_trip2[0] < 100000) {
                out.has_trip2 = 1u;
                out.today_dist_km = static_cast<float>(veh.raw_trip2[0]) * 0.1f;
            }
            if (veh.raw_trip2[2] > 0 && veh.raw_trip2[2] < 20000) {
                out.has_trip2 = 1u;
                out.today_avg_wh_km = static_cast<float>(veh.raw_trip2[2]) * 0.1f;
            }
            if (veh.raw_trip2[4] >= 0 && veh.raw_trip2[4] < 240 &&
                veh.raw_trip2[5] >= 0 && veh.raw_trip2[5] < 60 &&
                (veh.raw_trip2[4] > 0 || veh.raw_trip2[5] > 0)) {
                out.has_trip2 = 1u;
                out.today_time_h = static_cast<uint16_t>(veh.raw_trip2[4]);
                out.today_time_m = static_cast<uint8_t>(veh.raw_trip2[5]);
            }
            if (lastDrivePollMs_ > 0 && nowMs > lastDrivePollMs_ && (nowMs - lastDrivePollMs_) < 2500ULL) {
                if (out.speed_kmh > 0.5f && out.gear != 0u) {
                    sessionDriveSec_ += static_cast<double>(nowMs - lastDrivePollMs_) * 0.001;
                }
            }
            lastDrivePollMs_ = nowMs;
            out.session_drive_sec = sessionDriveSec_;

            /* 60s 2Hz waveform ring buffer */
            out.ring_head  = veh.ring_head % HK_VEHICLE_RING_LEN;
            out.ring_count = veh.ring_count > HK_VEHICLE_RING_LEN ? HK_VEHICLE_RING_LEN : veh.ring_count;
            std::memcpy(out.power_ring_10w, veh.power_ring_10w, sizeof(out.power_ring_10w));
            std::memcpy(out.speed_ring_10x, veh.speed_ring_10x, sizeof(out.speed_ring_10x));
            if (out.ring_count > 0u) out.valid_mask |= HAS_WAVEFORM_RING;

            /* TPMS (filter 0 / 0xFF / 0xFFFF and honor valid_mask bit3/bit4) */
            const bool fValid = ((veh.valid_mask & 8u) != 0u) &&
                                veh.front_tire_kpa >= 30u && veh.front_tire_kpa <= 450u &&
                                veh.front_tire_kpa != 0xFFu && veh.front_tire_kpa != 0xFFFFu;
            const bool rValid = ((veh.valid_mask & 16u) != 0u) &&
                                veh.rear_tire_kpa >= 30u && veh.rear_tire_kpa <= 450u &&
                                veh.rear_tire_kpa != 0xFFu && veh.rear_tire_kpa != 0xFFFFu;
            if (fValid) {
                out.front_tire_kpa = veh.front_tire_kpa;
                out.front_tire_bar = static_cast<float>(veh.front_tire_kpa) * 0.01f;
                out.front_tire_c   = veh.front_tire_c;
                out.valid_mask    |= HAS_FRONT_TIRE;
            }
            if (rValid) {
                out.rear_tire_kpa  = veh.rear_tire_kpa;
                out.rear_tire_bar  = static_cast<float>(veh.rear_tire_kpa) * 0.01f;
                out.rear_tire_c    = veh.rear_tire_c;
                out.valid_mask    |= HAS_REAR_TIRE;
            }

            /* Pre-reserved multi-source IMU */
            const bool imuOn = ((veh.flags & HK_VFLAG_IMU_ONLINE) != 0u) || ((veh.valid_mask & (1u << 5)) != 0u);
            const bool imuCal = imuOn && (((veh.flags & HK_VFLAG_IMU_CALIBRATED) != 0u) || ((veh.valid_mask & (1u << 6)) != 0u));
            out.imu_online     = imuOn;
            out.imu_calibrated = imuCal;
            if (imuOn) {
                out.valid_mask |= HAS_IMU_ONLINE;
                if (imuCal) out.valid_mask |= HAS_IMU_CAL;
                out.imu_roll_deg     = std::isfinite(veh.imu_roll_deg) ? veh.imu_roll_deg : 0.0f;
                out.imu_pitch_deg    = std::isfinite(veh.imu_pitch_deg) ? veh.imu_pitch_deg : 0.0f;
                out.imu_lon_g        = std::isfinite(veh.imu_lon_g) ? veh.imu_lon_g : 0.0f;
                out.imu_lat_g        = std::isfinite(veh.imu_lat_g) ? veh.imu_lat_g : 0.0f;
                out.imu_max_lean_deg = std::isfinite(veh.imu_max_lean_deg) ? veh.imu_max_lean_deg : 0.0f;
                std::memcpy(out.imu_raw, veh.imu_raw, sizeof(out.imu_raw));
                out.combined_g       = std::hypotf(out.imu_lon_g, out.imu_lat_g);

                if (out.imu_roll_deg < 0.0f && -out.imu_roll_deg > maxLeftLean_) {
                    maxLeftLean_ = -out.imu_roll_deg;
                }
                if (out.imu_roll_deg > 0.0f && out.imu_roll_deg > maxRightLean_) {
                    maxRightLean_ = out.imu_roll_deg;
                }
                if (out.combined_g > peakG_) peakG_ = out.combined_g;

                if (nowMs >= lastTrailMs_ + 80ULL || trailCount_ == 0u) {
                    lastTrailMs_ = nowMs;
                    trailRing_[trailHead_] = { out.imu_lon_g, out.imu_lat_g };
                    trailHead_ = (trailHead_ + 1u) & 7u;
                    if (trailCount_ < 8u) ++trailCount_;
                }
                if (nowMs >= lastDiagMs_ + 2000ULL) {
                    lastDiagMs_ = nowMs;
                    refreshImuDiagSource();
                }
            }
            out.max_left_lean_deg  = maxLeftLean_;
            out.max_right_lean_deg = maxRightLean_;
            out.peak_g             = peakG_;
            std::snprintf(out.imu_source, sizeof(out.imu_source), "%s", imuSrc_);
            out.g_trail_len = trailCount_;
            for (uint8_t i = 0; i < trailCount_; ++i) {
                const uint8_t idx = static_cast<uint8_t>((trailHead_ + 8u - 1u - i) & 7u);
                out.g_trail[i] = trailRing_[idx];
            }
        }

        /* Optional Purser BLE dual-source fusion (never mutates native cluster bar). */
        PurserShmView pshm;
        std::memset(&pshm, 0, sizeof(pshm));
        if (readPurserPrefix(pshm, nowMs)) {
            if (pshm.ecu.connected && !pshm.ecu.signal_timeout) {
                out.valid_mask |= HAS_PURSER_ECU;
                if (pshm.ecu.voltage_v > 10.0) out.pack_voltage_v = static_cast<float>(pshm.ecu.voltage_v);
                out.pack_current_a = static_cast<float>(pshm.ecu.bus_current_a);
                out.curr_estimated = false;
                out.power_kw       = static_cast<float>(pshm.ecu.power_kw);
                out.power_w        = out.power_kw * 1000.0f;
                if (pshm.ecu.phase_current_valid) {
                    out.phase_current_a = static_cast<float>(pshm.ecu.phase_current_a);
                }
                if (pshm.ecu.temp_valid) {
                    const float ct = static_cast<float>(pshm.ecu.controller_temp_c);
                    const float mt = static_cast<float>(pshm.ecu.motor_temp_c);
                    if (isTempValid(ct)) { out.ctrl_temp_c = ct; out.valid_mask |= HAS_CTRL_TEMP; }
                    if (isTempValid(mt)) { out.motor_temp_c = mt; out.valid_mask |= HAS_MOTOR_TEMP; }
                }
                if (pshm.ecu.soc_pct >= 0 && pshm.ecu.soc_pct <= 100) {
                    out.soc_pct = static_cast<float>(pshm.ecu.soc_pct);
                }
            }
            if (pshm.bms.connected && pshm.bms.available && !pshm.bms.signal_timeout) {
                out.valid_mask |= HAS_PURSER_BMS;
                if (pshm.bms.pack_voltage_v > 10.0) out.pack_voltage_v = static_cast<float>(pshm.bms.pack_voltage_v);
                out.pack_current_a = static_cast<float>(pshm.bms.current_a);
                out.curr_estimated = false;
                if (pshm.bms.power_valid) {
                    out.power_kw = static_cast<float>(pshm.bms.power_kw);
                    out.power_w  = out.power_kw * 1000.0f;
                }
                if (pshm.bms.soc_pct >= 0 && pshm.bms.soc_pct <= 100) {
                    out.soc_pct = static_cast<float>(pshm.bms.soc_pct);
                }
                const float bt = static_cast<float>(pshm.bms.temperature_c);
                if (isTempValid(bt)) { out.pack_temp_c = bt; out.valid_mask |= HAS_PACK_TEMP; }
                out.cycle_count      = pshm.bms.cycle_count;
                out.remaining_cap_ah = static_cast<float>(pshm.bms.remaining_capacity_ah);

                int cc = pshm.bms.cell_count;
                if (cc > kPurserMaxBmsCells) cc = kPurserMaxBmsCells;
                double cmax = 0.0, cmin = 99.0;
                int goodCells = 0;
                for (int i = 0; i < cc; ++i) {
                    const double v = pshm.bms.cell_voltage_v[i];
                    if (v >= 1.5 && v <= 5.0) {
                        if (v > cmax) cmax = v;
                        if (v < cmin) cmin = v;
                        ++goodCells;
                    }
                }
                if (goodCells >= 2) {
                    out.cell_max_v = static_cast<float>(cmax);
                    out.cell_min_v = static_cast<float>(cmin);
                    out.vdiff_mv   = static_cast<float>((cmax - cmin) * 1000.0);
                    out.valid_mask |= HAS_CELL_STATS;
                } else if (pshm.bms.cell_diff_valid) {
                    out.vdiff_mv   = static_cast<float>(pshm.bms.cell_diff_v * 1000.0);
                    out.valid_mask |= HAS_CELL_STATS;
                }
            }
        }

        /* Home UI context SHM (active tab, FN7 info group, BT music/phone/cast & native formatted trip strings) */
        HkHomeCtxShm hctx;
        std::memset(&hctx, 0, sizeof(hctx));
        if (readHomeCtxPrefix(hctx, nowMs)) {
            if (hctx.toolbar_state) out.home_toolbar_state = hctx.toolbar_state;
            out.home_info_group = hctx.info_group % 3u;
            out.music_playing   = hctx.music_playing;
            out.phone_connected = hctx.phone_connected;
            out.cast_connected     = hctx.cast_connected;
            out.home_charge_widget = hctx.reserved[0];
            out.home_lang_en       = hctx.reserved[1] ? 1u : 0u;
            out.tire_unit          = (hctx.reserved[2] >= 1u && hctx.reserved[2] <= 3u) ? hctx.reserved[2] : 2u;
            out.temp_f             = hctx.reserved[3] ? 1u : 0u;
            std::memcpy(out.music_title, hctx.music_title, sizeof(out.music_title));
            out.music_title[sizeof(out.music_title) - 1] = '\0';
            std::memcpy(out.music_artist, hctx.music_artist, sizeof(out.music_artist));
            out.music_artist[sizeof(out.music_artist) - 1] = '\0';
            out.music_cur_s    = hctx.music_cur_s;
            out.music_tot_s    = hctx.music_tot_s;
            out.music_has_time = (hctx.music_has_time != 0u && hctx.music_tot_s > 0u) ? 1u : 0u;
            std::memcpy(out.cruise_str, hctx.cruise_str, sizeof(hctx.cruise_str));
            out.cruise_str[sizeof(out.cruise_str) - 1] = '\0';
            std::memcpy(out.today_trip_str, hctx.today_trip_str, sizeof(out.today_trip_str));
            out.today_trip_str[sizeof(out.today_trip_str) - 1] = '\0';
            std::memcpy(out.today_energy_str, hctx.today_energy_str, sizeof(out.today_energy_str));
            out.today_energy_str[sizeof(out.today_energy_str) - 1] = '\0';
            std::memcpy(out.today_avg_str, hctx.today_avg_str, sizeof(out.today_avg_str));
            out.today_avg_str[sizeof(out.today_avg_str) - 1] = '\0';
            std::memcpy(out.today_time_str, hctx.today_time_str, sizeof(out.today_time_str));
            out.today_time_str[sizeof(out.today_time_str) - 1] = '\0';
            std::memcpy(out.trip1_str, hctx.trip1_str, sizeof(out.trip1_str));
            out.trip1_str[sizeof(out.trip1_str) - 1] = '\0';
            std::memcpy(out.odo_str, hctx.odo_str, sizeof(out.odo_str));
            out.odo_str[sizeof(out.odo_str) - 1] = '\0';
        }
        if (out.home_toolbar_state == 0u) out.home_toolbar_state = 12u;
        if (out.tire_unit < 1u || out.tire_unit > 3u) out.tire_unit = 2u; /* AE5i/AE7 factory default: kPa */
        if (out.charge_power_w < 10.0f) {
            if (std::fabs(out.power_w) >= 10.0f) {
                out.charge_power_w = std::fabs(out.power_w);
            } else if (out.pack_voltage_v > 1.0f && std::fabs(out.pack_current_a) >= 0.05f) {
                out.charge_power_w = std::fabs(out.pack_voltage_v * out.pack_current_a);
            }
        }

        return haveVeh || ((out.valid_mask & (HAS_PURSER_ECU | HAS_PURSER_BMS)) != 0u);
    }

    /* Declarative dotted-path query (zeewho-labs/themes convention). */
    static bool queryNumber(const Snapshot &s, const char *path, float &valOut)
    {
        if (!path || !path[0]) return false;
        if (std::strcmp(path, "speed.kmh") == 0)           { valOut = s.speed_kmh; return s.vehicle_online; }
        if (std::strcmp(path, "drive.gear_num") == 0)      { valOut = static_cast<float>(s.gear); return s.vehicle_online; }
        if (std::strcmp(path, "drive.mode_num") == 0)      { valOut = static_cast<float>(s.ride_mode); return s.vehicle_online; }
        if (std::strcmp(path, "drive.rpm") == 0)           { valOut = static_cast<float>(s.rpm); return s.vehicle_online; }
        if (std::strcmp(path, "drive.lean_deg") == 0)      { valOut = s.imu_roll_deg; return (s.valid_mask & HAS_IMU_ONLINE) != 0u; }
        if (std::strcmp(path, "drive.pitch_deg") == 0)     { valOut = s.imu_pitch_deg; return (s.valid_mask & HAS_IMU_ONLINE) != 0u; }
        if (std::strcmp(path, "drive.lon_g") == 0)         { valOut = s.imu_lon_g; return (s.valid_mask & HAS_IMU_ONLINE) != 0u; }
        if (std::strcmp(path, "drive.lat_g") == 0)         { valOut = s.imu_lat_g; return (s.valid_mask & HAS_IMU_ONLINE) != 0u; }
        if (std::strcmp(path, "drive.combined_g") == 0)    { valOut = s.combined_g; return (s.valid_mask & HAS_IMU_ONLINE) != 0u; }
        if (std::strcmp(path, "drive.peak_g") == 0)        { valOut = s.peak_g; return (s.valid_mask & HAS_IMU_ONLINE) != 0u; }
        if (std::strcmp(path, "drive.max_lean_deg") == 0)  { valOut = s.imu_max_lean_deg; return (s.valid_mask & HAS_IMU_ONLINE) != 0u; }
        if (std::strcmp(path, "drive.max_left_lean") == 0) { valOut = s.max_left_lean_deg; return (s.valid_mask & HAS_IMU_ONLINE) != 0u; }
        if (std::strcmp(path, "drive.max_right_lean") == 0){ valOut = s.max_right_lean_deg; return (s.valid_mask & HAS_IMU_ONLINE) != 0u; }
        if (std::strcmp(path, "battery.power_w") == 0)     { valOut = s.power_w; return s.vehicle_online || (s.valid_mask & (HAS_PURSER_ECU|HAS_PURSER_BMS)); }
        if (std::strcmp(path, "battery.power_kw") == 0)    { valOut = s.power_kw; return s.vehicle_online || (s.valid_mask & (HAS_PURSER_ECU|HAS_PURSER_BMS)); }
        if (std::strcmp(path, "battery.voltage_v") == 0)   { valOut = s.pack_voltage_v; return s.pack_voltage_v > 1.0f; }
        if (std::strcmp(path, "battery.current_a") == 0)   { valOut = s.pack_current_a; return s.vehicle_online || (s.valid_mask & (HAS_PURSER_ECU|HAS_PURSER_BMS)); }
        if (std::strcmp(path, "battery.soc_pct") == 0)     { valOut = s.soc_pct; return s.vehicle_online || (s.valid_mask & (HAS_PURSER_ECU|HAS_PURSER_BMS)); }
        if (std::strcmp(path, "battery.temp_c") == 0)      { valOut = s.pack_temp_c; return (s.valid_mask & HAS_PACK_TEMP) != 0u; }
        if (std::strcmp(path, "battery.vdiff_mv") == 0)    { valOut = s.vdiff_mv; return (s.valid_mask & HAS_CELL_STATS) != 0u; }
        if (std::strcmp(path, "battery.cell_max_v") == 0)  { valOut = s.cell_max_v; return (s.valid_mask & HAS_CELL_STATS) != 0u; }
        if (std::strcmp(path, "battery.cell_min_v") == 0)  { valOut = s.cell_min_v; return (s.valid_mask & HAS_CELL_STATS) != 0u; }
        if (std::strcmp(path, "battery.rem_ah") == 0)      { valOut = s.remaining_cap_ah; return (s.valid_mask & HAS_PURSER_BMS) != 0u; }
        if (std::strcmp(path, "battery.cycles") == 0)      { valOut = static_cast<float>(s.cycle_count); return (s.valid_mask & HAS_PURSER_BMS) != 0u; }
        if (std::strcmp(path, "battery.12v_v") == 0)       { valOut = s.batt_12v_v; return s.batt_12v_v > 1.0f; }
        if (std::strcmp(path, "motor.temp_c") == 0)        { valOut = s.motor_temp_c; return (s.valid_mask & HAS_MOTOR_TEMP) != 0u; }
        if (std::strcmp(path, "ctrl.temp_c") == 0)         { valOut = s.ctrl_temp_c; return (s.valid_mask & HAS_CTRL_TEMP) != 0u; }
        if (std::strcmp(path, "tire.front_bar") == 0)      { valOut = s.front_tire_bar; return (s.valid_mask & HAS_FRONT_TIRE) != 0u; }
        if (std::strcmp(path, "tire.rear_bar") == 0)       { valOut = s.rear_tire_bar; return (s.valid_mask & HAS_REAR_TIRE) != 0u; }
        if (std::strcmp(path, "tire.front_kpa") == 0)      { valOut = static_cast<float>(s.front_tire_kpa); return (s.valid_mask & HAS_FRONT_TIRE) != 0u; }
        if (std::strcmp(path, "tire.rear_kpa") == 0)       { valOut = static_cast<float>(s.rear_tire_kpa); return (s.valid_mask & HAS_REAR_TIRE) != 0u; }
        if (std::strcmp(path, "tire.front_c") == 0)        { valOut = static_cast<float>(s.front_tire_c); return (s.valid_mask & HAS_FRONT_TIRE) != 0u; }
        if (std::strcmp(path, "tire.rear_c") == 0)         { valOut = static_cast<float>(s.rear_tire_c); return (s.valid_mask & HAS_REAR_TIRE) != 0u; }
        if (std::strcmp(path, "trip.dist_km") == 0)        { valOut = static_cast<float>(s.trip_distance_km); return s.vehicle_online; }
        if (std::strcmp(path, "trip.energy_wh") == 0)      { valOut = static_cast<float>(s.trip_energy_wh); return s.vehicle_online; }
        if (std::strcmp(path, "trip.regen_wh") == 0)       { valOut = static_cast<float>(s.regen_energy_wh); return s.vehicle_online; }
        if (std::strcmp(path, "trip.wh_per_km") == 0)      { valOut = s.trip_wh_per_km; return s.vehicle_online && s.trip_distance_km >= 0.05; }
        if (std::strcmp(path, "trip.max_speed") == 0)      { valOut = s.max_speed_kmh; return s.vehicle_online; }
        if (std::strcmp(path, "trip.avg_speed") == 0)      { valOut = s.avg_speed_kmh; return s.vehicle_online; }
        if (std::strcmp(path, "trip.max_power_kw") == 0)   { valOut = s.max_power_kw; return s.vehicle_online; }
        if (std::strcmp(path, "odo.km") == 0)              { valOut = s.odo_km; return s.vehicle_online; }
        if (std::strcmp(path, "range.km") == 0)            { valOut = s.est_range_km; return s.vehicle_online; }
        if (std::strcmp(path, "home.tab_state") == 0)      { valOut = static_cast<float>(s.home_toolbar_state ? s.home_toolbar_state : 12u); return true; }
        if (std::strcmp(path, "home.info_group") == 0)     { valOut = static_cast<float>(s.home_info_group % 3u); return true; }
        if (std::strcmp(path, "music.playing") == 0)       { valOut = static_cast<float>(s.music_playing ? 1 : 0); return true; }
        if (std::strcmp(path, "music.progress") == 0) {
            if (!s.music_has_time || s.music_tot_s == 0u) { valOut = 0.0f; return false; }
            float pct = (static_cast<float>(s.music_cur_s) * 100.0f) / static_cast<float>(s.music_tot_s);
            if (pct < 0.0f) pct = 0.0f;
            if (pct > 100.0f) pct = 100.0f;
            valOut = pct;
            return true;
        }
        if (std::strcmp(path, "drive.cruise") == 0)        { valOut = s.cruise ? 1.0f : 0.0f; return s.vehicle_online; }
        if (std::strcmp(path, "phone.connected") == 0)     { valOut = static_cast<float>(s.phone_connected ? 1 : 0); return true; }
        if (std::strcmp(path, "cast.connected") == 0)      { valOut = static_cast<float>(s.cast_connected ? 1 : 0); return true; }
        if (std::strcmp(path, "home.charge_widget") == 0)  { valOut = static_cast<float>((s.charging || s.home_charge_widget) ? 1 : 0); return true; }
        if (std::strcmp(path, "home.lang_en") == 0)        { valOut = static_cast<float>(s.home_lang_en ? 1 : 0); return true; }
        if (std::strcmp(path, "charge.power_kw") == 0)     { valOut = s.charge_power_w * 0.001f; return s.charge_power_w >= 10.0f; }
        if (std::strcmp(path, "charge.remain_min") == 0)   { valOut = static_cast<float>(s.charge_remain_min); return s.has_charge_remain != 0u; }
        if (std::strcmp(path, "sys.cpu_pct") == 0)         { valOut = s.sys_cpu_pct; return s.sys_valid != 0u; }
        if (std::strcmp(path, "sys.mem_pct") == 0)         { valOut = s.sys_mem_pct; return s.sys_valid != 0u; }
        if (std::strcmp(path, "sys.rss_mb") == 0)          { valOut = s.sys_rss_mb;  return s.sys_valid != 0u; }
        return false;
    }

    static void formatPressure(uint16_t kpa, uint8_t unit, char *out, size_t cap)
    {
        if (unit == 1u) {
            std::snprintf(out, cap, "%.2f bar", static_cast<double>(kpa) * 0.01);
        } else if (unit == 3u) {
            std::snprintf(out, cap, "%.0f psi", static_cast<double>(kpa) * 0.1450377);
        } else {
            std::snprintf(out, cap, "%u kPa", static_cast<unsigned>(kpa));
        }
    }

    static void formatTireTemp(int16_t tempC, uint8_t tempF, char *out, size_t cap)
    {
        if (tempF) {
            std::snprintf(out, cap, "%.0f\xC2\xB0""F", static_cast<double>(tempC) * 1.8 + 32.0);
        } else {
            std::snprintf(out, cap, "%d\xC2\xB0""C", static_cast<int>(tempC));
        }
    }

    static bool isBadTripStr(const char *s)
    {
        if (!s || !s[0]) return false;
        return std::strstr(s, "kPa") || std::strstr(s, "kpa") ||
               std::strstr(s, "bar") || std::strstr(s, "BAR") ||
               std::strstr(s, "psi") || std::strstr(s, "PSI") ||
               std::strstr(s, "\xC2\xB0""C") || std::strstr(s, "\xC2\xB0""F");
    }

    static void formatTimeWithUnits(const char *raw, uint8_t isEn, char *out, size_t cap)
    {
        if (!raw || !raw[0]) { std::snprintf(out, cap, "--"); return; }
        /* Already contains h/min/m units? */
        if (std::strchr(raw, 'h') || std::strchr(raw, 'H') ||
            std::strstr(raw, "min") || std::strstr(raw, "MIN")) {
            std::snprintf(out, cap, "%s", raw);
            return;
        }
        /* H:MM or HH:MM format -> add explicit units */
        const char *colon = std::strchr(raw, ':');
        if (colon) {
            const int hh = std::atoi(raw);
            const int mm = std::atoi(colon + 1);
            if (hh > 0) std::snprintf(out, cap, isEn ? "%dh %02dm" : "%dh %02dmin", hh, mm);
            else std::snprintf(out, cap, isEn ? "%dm" : "%dmin", mm);
            return;
        }
        /* Bare digits -> treat as minutes */
        bool allDig = true;
        for (const char *p = raw; *p; ++p) {
            if (*p < '0' || *p > '9') { allDig = false; break; }
        }
        if (allDig) {
            std::snprintf(out, cap, isEn ? "%sm" : "%smin", raw);
            return;
        }
        std::snprintf(out, cap, "%s", raw);
    }

    static bool queryString(const Snapshot &s, const char *path, const char *fmt, char *out, size_t cap)
    {
        if (!out || cap == 0) return false;
        out[0] = '\0';
        if (!path || !path[0]) return false;
        if (std::strcmp(path, "home.tab_name") == 0) {
            std::snprintf(out, cap, "%s", homeTabName(s.home_toolbar_state ? s.home_toolbar_state : 12u));
            return true;
        }
        if (std::strcmp(path, "home.tab_label") == 0) {
            if (s.home_lang_en) {
                const uint8_t tb = s.home_toolbar_state ? s.home_toolbar_state : 12u;
                const char *en = "Home";
                switch (tb) {
                    case 1:
                    case 2:  en = "Cast"; break;
                    case 3:  en = "Phone"; break;
                    case 4:
                    case 8:  en = "Recents"; break;
                    case 5:
                    case 6:
                    case 7:  en = "Call"; break;
                    case 9:
                    case 10: en = "Music"; break;
                    case 12: en = "Home"; break;
                    case 13: en = "Settings"; break;
                    case 14: en = "HaruKaze"; break;
                    default: en = "Home"; break;
                }
                std::snprintf(out, cap, "%s", en);
            } else {
                std::snprintf(out, cap, "%s", homeTabLabel(s.home_toolbar_state ? s.home_toolbar_state : 12u));
            }
            return true;
        }
        if (std::strcmp(path, "home.info_group_name") == 0) {
            std::snprintf(out, cap, "%s", homeInfoGroupName(s.home_info_group));
            return true;
        }
        if (std::strcmp(path, "home.lang") == 0) {
            std::snprintf(out, cap, "%s", s.home_lang_en ? "en" : "zh");
            return true;
        }
        if (std::strcmp(path, "charge.remain_str") == 0) {
            if (!s.has_charge_remain || s.charge_remain_min == 0u) return false;
            const unsigned h = s.charge_remain_min / 60u;
            const unsigned m = s.charge_remain_min % 60u;
            if (h > 0u) std::snprintf(out, cap, "%uh %02um", h, m);
            else std::snprintf(out, cap, "%um", m);
            return true;
        }
        if (std::strcmp(path, "music.title") == 0) {
            std::snprintf(out, cap, "%s", s.music_title[0] ? s.music_title : (s.home_lang_en ? "Not Playing" : "\xE6\x9C\xAA\xE6\x92\xAD\xE6\x94\xBE"));
            return s.music_title[0] != '\0';
        }
        if (std::strcmp(path, "music.artist") == 0) {
            const char *fb = s.home_lang_en ? (s.phone_connected ? "BT Music" : "Pair Phone")
                                            : (s.phone_connected ? "\xE8\x93\x9D\xE7\x89\x99\xE9\x9F\xB3\xE4\xB9\x90" : "\xE8\xAF\xB7\xE8\xBF\x9E\xE6\x8E\xA5\xE6\x89\x8B\xE6\x9C\xBA");
            std::snprintf(out, cap, "%s", s.music_artist[0] ? s.music_artist : fb);
            return s.music_artist[0] != '\0';
        }
        if (std::strcmp(path, "music.state") == 0) {
            std::snprintf(out, cap, "%s", s.music_playing ? "PLAYING" : (s.home_toolbar_state == 9 ? "PAUSED" : "IDLE"));
            return true;
        }
        if (std::strcmp(path, "music.cur_time") == 0) {
            if (!s.music_has_time || s.music_tot_s == 0u) { std::snprintf(out, cap, "--:--"); return false; }
            const unsigned cur = (s.music_cur_s <= s.music_tot_s) ? s.music_cur_s : s.music_tot_s;
            std::snprintf(out, cap, "%02u:%02u", cur / 60u, cur % 60u);
            return true;
        }
        if (std::strcmp(path, "music.tot_time") == 0) {
            if (!s.music_has_time || s.music_tot_s == 0u) { std::snprintf(out, cap, "--:--"); return false; }
            std::snprintf(out, cap, "%02u:%02u", s.music_tot_s / 60u, s.music_tot_s % 60u);
            return true;
        }
        if (std::strcmp(path, "drive.cruise_state") == 0) {
            std::snprintf(out, cap, "%s", s.cruise ? "ON" : "OFF");
            return true;
        }
        if (std::strcmp(path, "drive.cruise_speed") == 0) {
            if (!s.cruise || !s.cruise_str[0]) { out[0] = '\0'; return false; }
            std::snprintf(out, cap, "%s", s.cruise_str);
            return true;
        }
        if (std::strcmp(path, "phone.status") == 0) {
            std::snprintf(out, cap, "%s", s.phone_connected ? "CONNECTED" : "DISCONNECTED");
            return true;
        }
        if (std::strcmp(path, "cast.status") == 0) {
            std::snprintf(out, cap, "%s", s.cast_connected ? "CONNECTED" : "READY");
            return true;
        }
        if (std::strcmp(path, "tire.unit") == 0) {
            std::snprintf(out, cap, "%s", (s.tire_unit == 1u) ? "bar" : ((s.tire_unit == 3u) ? "psi" : "kPa"));
            return true;
        }
        if (std::strcmp(path, "tire.front_pressure_str") == 0) {
            if ((s.valid_mask & HAS_FRONT_TIRE) == 0u) { std::snprintf(out, cap, "--"); return false; }
            formatPressure(s.front_tire_kpa, s.tire_unit, out, cap);
            return true;
        }
        if (std::strcmp(path, "tire.rear_pressure_str") == 0) {
            if ((s.valid_mask & HAS_REAR_TIRE) == 0u) { std::snprintf(out, cap, "--"); return false; }
            formatPressure(s.rear_tire_kpa, s.tire_unit, out, cap);
            return true;
        }
        if (std::strcmp(path, "tire.front_temp_str") == 0) {
            if ((s.valid_mask & HAS_FRONT_TIRE) == 0u) { std::snprintf(out, cap, "--"); return false; }
            formatTireTemp(s.front_tire_c, s.temp_f, out, cap);
            return true;
        }
        if (std::strcmp(path, "tire.rear_temp_str") == 0) {
            if ((s.valid_mask & HAS_REAR_TIRE) == 0u) { std::snprintf(out, cap, "--"); return false; }
            formatTireTemp(s.rear_tire_c, s.temp_f, out, cap);
            return true;
        }
        if (std::strcmp(path, "trip.today_km") == 0) {
            if (s.today_trip_str[0] && !isBadTripStr(s.today_trip_str)) {
                std::snprintf(out, cap, "%s", s.today_trip_str);
                return true;
            }
            if (s.today_dist_km > 0.0f) {
                std::snprintf(out, cap, "%.1f km", static_cast<double>(s.today_dist_km));
                return true;
            }
            std::snprintf(out, cap, "%.1f km", s.trip_distance_km);
            return s.vehicle_online;
        }
        if (std::strcmp(path, "trip.today_kwh") == 0) {
            if (s.today_energy_str[0] && !isBadTripStr(s.today_energy_str)) {
                std::snprintf(out, cap, "%s", s.today_energy_str);
                return true;
            }
            if (s.today_dist_km > 0.0f && s.today_avg_wh_km > 0.0f) {
                const double kwh = static_cast<double>(s.today_dist_km) * static_cast<double>(s.today_avg_wh_km) * 0.001;
                std::snprintf(out, cap, "%.2f kWh", kwh);
                return true;
            }
            std::snprintf(out, cap, "%.2f kWh", s.trip_energy_wh * 0.001);
            return s.vehicle_online;
        }
        if (std::strcmp(path, "trip.today_avg") == 0) {
            if (s.today_avg_str[0] && !isBadTripStr(s.today_avg_str)) {
                std::snprintf(out, cap, "%s", s.today_avg_str);
                return true;
            }
            if (s.today_avg_wh_km > 0.0f) {
                std::snprintf(out, cap, "%.1f Wh/km", static_cast<double>(s.today_avg_wh_km));
                return true;
            }
            if (s.trip_distance_km >= 0.05) {
                std::snprintf(out, cap, "%.1f Wh/km", static_cast<double>(s.trip_wh_per_km));
                return true;
            }
            std::snprintf(out, cap, "--");
            return false;
        }
        if (std::strcmp(path, "trip.today_time") == 0) {
            if (s.today_time_str[0] && !isBadTripStr(s.today_time_str)) {
                formatTimeWithUnits(s.today_time_str, s.home_lang_en, out, cap);
                return true;
            }
            if (s.today_time_h > 0u || s.today_time_m > 0u) {
                if (s.today_time_h > 0u) {
                    std::snprintf(out, cap, s.home_lang_en ? "%uh %02um" : "%uh %02umin",
                                  static_cast<unsigned>(s.today_time_h), static_cast<unsigned>(s.today_time_m));
                } else {
                    std::snprintf(out, cap, s.home_lang_en ? "%um" : "%umin",
                                  static_cast<unsigned>(s.today_time_m));
                }
                return true;
            }
            if (s.session_drive_sec >= 1.0) {
                const unsigned mins = static_cast<unsigned>(s.session_drive_sec / 60.0);
                const unsigned hh = mins / 60u;
                const unsigned mm = mins % 60u;
                if (hh > 0u) std::snprintf(out, cap, s.home_lang_en ? "%uh %02um" : "%uh %02umin", hh, mm);
                else std::snprintf(out, cap, s.home_lang_en ? "%um" : "%umin", mm);
                return true;
            }
            std::snprintf(out, cap, "--");
            return false;
        }
        if (std::strcmp(path, "trip.trip1_km") == 0) {
            if (s.trip1_str[0] && !isBadTripStr(s.trip1_str)) {
                std::snprintf(out, cap, "%s", s.trip1_str);
                return true;
            }
            std::snprintf(out, cap, "%.2f km", s.trip_distance_km);
            return s.vehicle_online;
        }
        if (std::strcmp(path, "trip.odo_km") == 0) {
            if (s.odo_str[0] && !isBadTripStr(s.odo_str)) {
                std::snprintf(out, cap, "%s", s.odo_str);
                return true;
            }
            std::snprintf(out, cap, "%.1f km", static_cast<double>(s.odo_km));
            return s.vehicle_online;
        }
        if (std::strcmp(path, "drive.gear") == 0) {
            std::snprintf(out, cap, "%s", s.vehicle_online ? gearLabel(s.gear) : "P");
            return true;
        }
        if (std::strcmp(path, "drive.mode") == 0) {
            std::snprintf(out, cap, "%s", s.vehicle_online ? rideModeLabel(s.ride_mode) : "ECO");
            return true;
        }
        if (std::strcmp(path, "drive.status") == 0) {
            if (!s.vehicle_online) std::snprintf(out, cap, "OFFLINE");
            else if (s.charging)   std::snprintf(out, cap, "CHG");
            else if (s.cruise)     std::snprintf(out, cap, "CRUISE");
            else if (s.auto_hold)  std::snprintf(out, cap, "HOLD");
            else if (s.side_stand) std::snprintf(out, cap, "STAND");
            else if (s.ready)      std::snprintf(out, cap, "READY");
            else                   std::snprintf(out, cap, "PARK");
            return true;
        }
        float v = 0.0f;
        if (!queryNumber(s, path, v)) {
            std::snprintf(out, cap, "--");
            return false;
        }
        if (fmt && fmt[0]) {
            std::snprintf(out, cap, fmt, static_cast<double>(v));
        } else {
            std::snprintf(out, cap, "%.1f", static_cast<double>(v));
        }
        return true;
    }

private:
    bool ensureVehicleMapped(uint64_t nowMs)
    {
        if (vehMap_) return true;
        if (nowMs < vehMissUntilMs_) return false;
        const int fd = ::open(vehPath_, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) {
            if (errno == ENOENT) vehMissUntilMs_ = nowMs + 500ULL;
            return false;
        }
        struct stat st;
        if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 16) {
            ::close(fd);
            vehMissUntilMs_ = nowMs + 500ULL;
            return false;
        }
        const size_t sz = static_cast<size_t>(st.st_size);
        void *m = ::mmap(nullptr, sz, PROT_READ, MAP_SHARED, fd, 0);
        ::close(fd);
        if (m == MAP_FAILED) return false;
        vehMap_ = static_cast<const uint8_t *>(m);
        vehMapSize_ = sz;
        return true;
    }

    void unmapVehicle()
    {
        if (vehMap_) {
            ::munmap(const_cast<uint8_t *>(vehMap_), vehMapSize_);
            vehMap_ = nullptr;
            vehMapSize_ = 0;
        }
    }

    bool readVehiclePrefix(HkVehicleShm &out, uint64_t nowMs)
    {
        if (!ensureVehicleMapped(nowMs)) return false;
        /* If file grew (e.g. upgraded collector), remap to pick up new trailing fields. */
        if (vehMapSize_ < sizeof(HkVehicleShm) && nowMs >= lastSizeCheckMs_ + 1000ULL) {
            lastSizeCheckMs_ = nowMs;
            struct stat st;
            if (::stat(vehPath_, &st) == 0 && static_cast<size_t>(st.st_size) > vehMapSize_) {
                unmapVehicle();
                if (!ensureVehicleMapped(nowMs)) return false;
            }
        }
        const size_t copyBytes = (vehMapSize_ < sizeof(HkVehicleShm)) ? vehMapSize_ : sizeof(HkVehicleShm);
        const volatile uint32_t *hdr = reinterpret_cast<const volatile uint32_t *>(vehMap_);
        for (int attempt = 0; attempt < 4; ++attempt) {
            const uint32_t s1 = hdr[2]; /* seq */
            __sync_synchronize();
            if (s1 == 0u || (s1 & 1u) != 0u) continue;
            std::memset(&out, 0, sizeof(out));
            std::memcpy(&out, vehMap_, copyBytes);
            __sync_synchronize();
            if (hdr[2] == s1 && out.magic == HK_VEHICLE_SHM_MAGIC && out.version == HK_VEHICLE_SHM_VER) {
                return true;
            }
        }
        return false;
    }

    bool ensurePurserMapped(uint64_t nowMs)
    {
        if (purserMap_) return true;
        if (nowMs < purserMissUntilMs_) return false;
        const int fd = ::open(purserPath_, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) {
            if (errno == ENOENT) purserMissUntilMs_ = nowMs + 500ULL;
            return false;
        }
        struct stat st;
        if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 16) {
            ::close(fd);
            purserMissUntilMs_ = nowMs + 500ULL;
            return false;
        }
        const size_t sz = static_cast<size_t>(st.st_size);
        void *m = ::mmap(nullptr, sz, PROT_READ, MAP_SHARED, fd, 0);
        ::close(fd);
        if (m == MAP_FAILED) return false;
        purserMap_ = static_cast<const uint8_t *>(m);
        purserMapSize_ = sz;
        return true;
    }

    void unmapPurser()
    {
        if (purserMap_) {
            ::munmap(const_cast<uint8_t *>(purserMap_), purserMapSize_);
            purserMap_ = nullptr;
            purserMapSize_ = 0;
        }
    }

    bool readPurserPrefix(PurserShmView &out, uint64_t nowMs)
    {
        if (!ensurePurserMapped(nowMs)) return false;
        const size_t copyBytes = (purserMapSize_ < sizeof(PurserShmView)) ? purserMapSize_ : sizeof(PurserShmView);
        const volatile uint32_t *hdr = reinterpret_cast<const volatile uint32_t *>(purserMap_);
        for (int attempt = 0; attempt < 4; ++attempt) {
            const uint32_t s1 = hdr[2];
            __sync_synchronize();
            if (s1 == 0u || (s1 & 1u) != 0u) continue;
            std::memset(&out, 0, sizeof(out));
            std::memcpy(&out, purserMap_, copyBytes);
            __sync_synchronize();
            if (hdr[2] == s1 && out.magic == kPurserMagic) {
                return true;
            }
        }
        return false;
    }

    bool ensureHomeCtxMapped(uint64_t nowMs)
    {
        if (homeCtxMap_) return true;
        if (nowMs < homeCtxMissUntilMs_) return false;
        const int fd = ::open(homeCtxPath_, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) {
            if (errno == ENOENT) homeCtxMissUntilMs_ = nowMs + 500ULL;
            return false;
        }
        struct stat st;
        if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 16) {
            ::close(fd);
            homeCtxMissUntilMs_ = nowMs + 500ULL;
            return false;
        }
        const size_t sz = static_cast<size_t>(st.st_size);
        void *m = ::mmap(nullptr, sz, PROT_READ, MAP_SHARED, fd, 0);
        ::close(fd);
        if (m == MAP_FAILED) return false;
        homeCtxMap_ = static_cast<const uint8_t *>(m);
        homeCtxMapSize_ = sz;
        return true;
    }

    void unmapHomeCtx()
    {
        if (homeCtxMap_) {
            ::munmap(const_cast<uint8_t *>(homeCtxMap_), homeCtxMapSize_);
            homeCtxMap_ = nullptr;
            homeCtxMapSize_ = 0;
        }
    }

    bool readHomeCtxPrefix(HkHomeCtxShm &out, uint64_t nowMs)
    {
        if (!ensureHomeCtxMapped(nowMs)) return false;
        const size_t copyBytes = (homeCtxMapSize_ < sizeof(HkHomeCtxShm)) ? homeCtxMapSize_ : sizeof(HkHomeCtxShm);
        const volatile uint32_t *hdr = reinterpret_cast<const volatile uint32_t *>(homeCtxMap_);
        for (int attempt = 0; attempt < 4; ++attempt) {
            const uint32_t s1 = hdr[2];
            __sync_synchronize();
            if (s1 == 0u || (s1 & 1u) != 0u) continue;
            std::memset(&out, 0, sizeof(out));
            std::memcpy(&out, homeCtxMap_, copyBytes);
            __sync_synchronize();
            if (hdr[2] == s1 && out.magic == HK_HOME_CTX_MAGIC && out.version == HK_HOME_CTX_VERSION) {
                return true;
            }
        }
        return false;
    }

    void refreshImuDiagSource()
    {
        const int fd = ::open(imuDiagPath_, O_RDONLY | O_CLOEXEC);
        if (fd < 0) return;
        char buf[128] = {};
        const ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
        ::close(fd);
        if (n <= 0) return;
        const char *p = std::strstr(buf, "src=");
        if (!p) return;
        p += 4;
        size_t j = 0;
        while (*p && *p != ' ' && *p != '\n' && *p != '\r' && j + 1 < sizeof(imuSrc_)) {
            imuSrc_[j++] = *p++;
        }
        imuSrc_[j] = '\0';
    }

    const char    *vehPath_;
    const char    *purserPath_;
    const char    *imuDiagPath_;
    const char    *homeCtxPath_;
    const uint8_t *vehMap_            = nullptr;
    size_t         vehMapSize_        = 0;
    uint64_t       vehMissUntilMs_    = 0;
    uint64_t       lastSizeCheckMs_   = 0;

    const uint8_t *purserMap_         = nullptr;
    size_t         purserMapSize_     = 0;
    uint64_t       purserMissUntilMs_ = 0;

    const uint8_t *homeCtxMap_         = nullptr;
    size_t         homeCtxMapSize_     = 0;
    uint64_t       homeCtxMissUntilMs_ = 0;

    float          maxLeftLean_       = 0.0f;
    float          maxRightLean_      = 0.0f;
    float          peakG_             = 0.0f;
    GTrailPoint    trailRing_[8];
    uint8_t        trailHead_         = 0;
    uint8_t        trailCount_        = 0;
    uint64_t       lastTrailMs_       = 0;
    uint64_t       lastDiagMs_        = 0;
    double         sessionDriveSec_   = 0.0;
    uint64_t       lastDrivePollMs_   = 0;
    char           imuSrc_[32];
};

} // namespace hk_telem

#endif /* HK_TELEMETRY_H */
