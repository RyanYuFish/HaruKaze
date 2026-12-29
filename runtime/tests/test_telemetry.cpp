// Offline host unit tests for hk_telemetry.h & HkBridgeShm ABI (Stage 1)
#include "hk_bridge_shm.h"
#include "hk_telemetry.h"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

static void writeBlob(const char *path, const void *data, size_t len)
{
    int fd = ::open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    assert(fd >= 0);
    ssize_t w = ::write(fd, data, len);
    assert(w == (ssize_t)len);
    ::close(fd);
}

static bool approx(float a, float b, float eps = 0.02f)
{
    return std::fabs(a - b) <= eps;
}

int main()
{
    // 1. HkBridgeShm ABI & ARMv7 8-byte alignment check
    static_assert(sizeof(HkBridgeShm) == 248, "HkBridgeShm must remain 248B");
    static_assert(offsetof(HkBridgeShm, theme_magic) == 136, "theme_magic at 136");
    static_assert((offsetof(HkBridgeShm, theme_heartbeat_ms) % 8) == 0, "8B align");

    const char *vPath = "/tmp/test-hk-veh.shm";
    const char *pPath = "/tmp/test-hk-purser.shm";
    const char *dPath = "/tmp/test-hk-imudiag.txt";
    const char *cPath = "/tmp/test-hk-homectx.shm";
    ::unlink(vPath);
    ::unlink(pPath);
    ::unlink(dPath);
    ::unlink(cPath);

    // 2. Prefix-compatible read of an OLD/SHORTER HkVehicleShm (truncated before IMU fields)
    HkVehicleShm oldVeh{};
    oldVeh.magic = HK_VEHICLE_SHM_MAGIC;
    oldVeh.version = HK_VEHICLE_SHM_VER;
    oldVeh.seq = 2;
    oldVeh.flags = HK_VFLAG_VALID | HK_VFLAG_READY | HK_VFLAG_RIDING | HK_VFLAG_TEMP_VALID_MASK;
    oldVeh.gear = 2; // D
    oldVeh.speed_kmh = 54.3f;
    oldVeh.power_w = 3250.0f;
    oldVeh.pack_voltage_v = 78.4f;
    oldVeh.pack_current_a = 41.5f;
    oldVeh.soc_pct = 82;
    oldVeh.motor_temp_c = -40; // AE5i sentinel: must be rejected!
    oldVeh.ctrl_temp_c = -48;  // AE5i sentinel: must be rejected!
    oldVeh.pack_temp_c = 28;
    const size_t shortLen = offsetof(HkVehicleShm, valid_mask); // older struct without valid_mask/IMU
    assert(shortLen < sizeof(HkVehicleShm));
    writeBlob(vPath, &oldVeh, shortLen);

    {
        hk_telem::Reader rdr(vPath, pPath, dPath);
        hk_telem::Snapshot s{};
        assert(rdr.poll(s, 1000));
        assert(s.vehicle_online);
        assert(approx(s.speed_kmh, 54.3f));
        assert(approx(s.power_w, 3250.0f));
        assert(s.gear == 2);
        // -40 / -48 C sentinels cleared
        assert((s.valid_mask & hk_telem::HAS_MOTOR_TEMP) == 0u);
        assert((s.valid_mask & hk_telem::HAS_CTRL_TEMP) == 0u);
        // Trailing IMU fields zeroed safely
        assert(!s.imu_online);
        assert(approx(s.imu_roll_deg, 0.0f));

        char txt[32];
        assert(!hk_telem::Reader::queryString(s, "motor.temp_c", "%.0f", txt, sizeof(txt)));
        assert(std::strcmp(txt, "--") == 0);
    }

    // 3. Full HkVehicleShm: IMU lean peaks, 8-pt G trail, 60s ring, TPMS filtering
    HkVehicleShm fullVeh{};
    fullVeh.magic = HK_VEHICLE_SHM_MAGIC;
    fullVeh.version = HK_VEHICLE_SHM_VER;
    fullVeh.seq = 4;
    fullVeh.flags = HK_VFLAG_VALID | HK_VFLAG_READY | HK_VFLAG_RIDING |
                    HK_VFLAG_IMU_ONLINE | HK_VFLAG_IMU_CALIBRATED |
                    HK_VFLAG_TIRE_VALID | HK_VFLAG_TEMP_VALID_MASK;
    fullVeh.gear = 2;
    fullVeh.ride_mode = 1; // SPORT
    fullVeh.speed_kmh = 72.5f;
    fullVeh.power_w = -1450.0f; // regen
    fullVeh.pack_voltage_v = 79.2f;
    fullVeh.pack_current_a = -18.3f;
    fullVeh.soc_pct = 76;
    fullVeh.motor_temp_c = 55;
    fullVeh.ctrl_temp_c = -40; // sentinel even if valid_mask claims valid -> still rejected!
    fullVeh.pack_temp_c = 31;
    fullVeh.front_tire_kpa = 225;
    fullVeh.front_tire_c = 27;
    fullVeh.rear_tire_kpa = 0xFFFF; // invalid rear TPMS -> filtered!
    fullVeh.rear_tire_c = -40;
    fullVeh.valid_mask = 1u | 2u | 4u | 8u | 16u | 32u | 64u;
    fullVeh.ring_head = 3;
    fullVeh.ring_count = 3;
    fullVeh.power_ring_10w[0] = 100;
    fullVeh.power_ring_10w[1] = 250;
    fullVeh.power_ring_10w[2] = -145;
    fullVeh.speed_ring_10x[0] = 400;
    fullVeh.speed_ring_10x[1] = 600;
    fullVeh.speed_ring_10x[2] = 725;
    fullVeh.imu_roll_deg = 35.5f;
    fullVeh.imu_pitch_deg = -4.2f;
    fullVeh.imu_lon_g = 0.30f;
    fullVeh.imu_lat_g = 0.40f; // combined = 0.50G
    fullVeh.imu_max_lean_deg = 35.5f;
    fullVeh.imu_raw[0] = 100; fullVeh.imu_raw[1] = 200; fullVeh.imu_raw[2] = 4096;
    writeBlob(vPath, &fullVeh, sizeof(fullVeh));
    writeBlob(dPath, "src=gd32_vi2 ko=ok", 18);

    hk_telem::Reader rdr(vPath, pPath, dPath, cPath);
    hk_telem::Snapshot s{};
    assert(rdr.poll(s, 2000));
    assert(s.imu_online && s.imu_calibrated);
    assert(approx(s.imu_roll_deg, 35.5f));
    assert(approx(s.combined_g, 0.50f));
    assert(approx(s.max_right_lean_deg, 35.5f));
    assert(approx(s.max_left_lean_deg, 0.0f));
    assert(s.g_trail_len == 1);
    assert(std::strcmp(s.imu_source, "gd32_vi2") == 0);
    assert((s.valid_mask & hk_telem::HAS_MOTOR_TEMP) != 0u);
    assert((s.valid_mask & hk_telem::HAS_CTRL_TEMP) == 0u); // -40 blocked!
    // AE5i bogus raw-48 coolant value (e.g. +25 raw -> -23 C) must ALSO be blocked!
    {
        HkVehicleShm ae5Bad = fullVeh;
        ae5Bad.flags &= ~HK_VFLAG_PLATFORM_AE7;
        ae5Bad.ctrl_temp_c = -23;
        ae5Bad.valid_mask |= 2u;
        ae5Bad.seq += 2;
        writeBlob(vPath, &ae5Bad, sizeof(ae5Bad));
        hk_telem::Snapshot sBad{};
        assert(rdr.poll(sBad, 2010));
        assert((sBad.valid_mask & hk_telem::HAS_CTRL_TEMP) == 0u);

        HkVehicleShm ae7Ok = fullVeh;
        ae7Ok.flags |= HK_VFLAG_PLATFORM_AE7;
        ae7Ok.ctrl_temp_c = 37;
        ae7Ok.valid_mask |= 2u;
        ae7Ok.seq += 4;
        writeBlob(vPath, &ae7Ok, sizeof(ae7Ok));
        hk_telem::Snapshot sAe7{};
        assert(rdr.poll(sAe7, 2020));
        assert((sAe7.valid_mask & hk_telem::HAS_CTRL_TEMP) != 0u);
        assert(approx(sAe7.ctrl_temp_c, 37.0f));

        // Restore fullVeh for remaining checks
        fullVeh.seq += 6;
        writeBlob(vPath, &fullVeh, sizeof(fullVeh));
        assert(rdr.poll(s, 2030));
    }
    assert((s.valid_mask & hk_telem::HAS_FRONT_TIRE) != 0u);
    assert(approx(s.front_tire_bar, 2.25f));
    assert((s.valid_mask & hk_telem::HAS_REAR_TIRE) == 0u); // 0xFFFF blocked!
    assert((s.valid_mask & hk_telem::HAS_WAVEFORM_RING) != 0u);
    assert(s.power_ring_10w[2] == -145);

    // Push 9 more IMU samples -> verify left peak & 8-point trail ring wrap
    for (int i = 1; i <= 9; ++i) {
        fullVeh.seq += 2;
        fullVeh.imu_roll_deg = (i == 3) ? -28.4f : -10.0f;
        fullVeh.imu_lon_g = 0.05f * i;
        fullVeh.imu_lat_g = -0.10f * i;
        writeBlob(vPath, &fullVeh, sizeof(fullVeh));
        assert(rdr.poll(s, 2000 + (uint64_t)i * 100ULL));
    }
    assert(approx(s.max_left_lean_deg, 28.4f));
    assert(approx(s.max_right_lean_deg, 35.5f));
    assert(s.g_trail_len == 8);
    assert(approx(s.g_trail[0].lon_g, 0.45f));
    assert(approx(s.g_trail[0].lat_g, -0.90f));

    // 4. Purser BLE dual-source fusion override
    hk_telem::PurserShmView pshm{};
    pshm.magic = hk_telem::kPurserMagic;
    pshm.version = 6;
    pshm.seq = 2;
    pshm.daemon_alive = 1;
    pshm.ecu.connected = 1;
    pshm.ecu.signal_timeout = 0;
    pshm.ecu.voltage_v = 81.2;
    pshm.ecu.bus_current_a = 65.0;
    pshm.ecu.power_kw = 5.278;
    pshm.ecu.temp_valid = 1;
    pshm.ecu.controller_temp_c = 42.5;
    pshm.ecu.motor_temp_c = 58.0;
    pshm.ecu.soc_pct = 88;
    pshm.bms.connected = 1;
    pshm.bms.available = 1;
    pshm.bms.signal_timeout = 0;
    pshm.bms.pack_voltage_v = 81.4;
    pshm.bms.current_a = 64.5;
    pshm.bms.power_valid = 1;
    pshm.bms.power_kw = 5.25;
    pshm.bms.remaining_capacity_ah = 43.2;
    pshm.bms.cycle_count = 37;
    pshm.bms.temperature_c = 29.5;
    pshm.bms.soc_pct = 87;
    pshm.bms.cell_count = 4;
    pshm.bms.cell_voltage_v[0] = 4.072;
    pshm.bms.cell_voltage_v[1] = 4.060;
    pshm.bms.cell_voltage_v[2] = 4.085;
    pshm.bms.cell_voltage_v[3] = 4.068;
    writeBlob(pPath, &pshm, sizeof(pshm));

    // Advance past 500 ms ENOENT negative cache window
    assert(rdr.poll(s, 4000));
    assert((s.valid_mask & hk_telem::HAS_PURSER_ECU) != 0u);
    assert((s.valid_mask & hk_telem::HAS_PURSER_BMS) != 0u);
    assert((s.valid_mask & hk_telem::HAS_CELL_STATS) != 0u);
    assert((s.valid_mask & hk_telem::HAS_CTRL_TEMP) != 0u);
    assert(approx(s.ctrl_temp_c, 42.5f));
    assert(approx(s.pack_voltage_v, 81.4f));
    assert(approx(s.power_w, 5250.0f, 1.0f));
    assert(approx(s.cell_max_v, 4.085f, 0.001f));
    assert(approx(s.cell_min_v, 4.060f, 0.001f));
    assert(approx(s.vdiff_mv, 25.0f, 0.2f));
    assert(s.cycle_count == 37);

    float qv = 0.0f;
    assert(hk_telem::Reader::queryNumber(s, "battery.vdiff_mv", qv) && approx(qv, 25.0f, 0.2f));
    assert(hk_telem::Reader::queryNumber(s, "tire.front_bar", qv) && approx(qv, 2.25f));
    assert(!hk_telem::Reader::queryNumber(s, "tire.rear_bar", qv));

    // 5. HkHomeCtxShm read (toolbar tab, FN7 info group, BT music, native formatted trip strings)
    static_assert(sizeof(HkHomeCtxShm) == 512, "HkHomeCtxShm must be 512B");
    HkHomeCtxShm hctx{};
    hctx.magic = HK_HOME_CTX_MAGIC;
    hctx.version = HK_HOME_CTX_VERSION;
    hctx.seq = 2;
    hctx.toolbar_state = 9; // music
    hctx.info_group = 2;
    hctx.music_playing = 1;
    hctx.phone_connected = 1;
    hctx.cast_connected = 0;
    std::snprintf(hctx.music_title, sizeof(hctx.music_title), "Night Cruise");
    std::snprintf(hctx.music_artist, sizeof(hctx.music_artist), "ZEEHO Sound");
    std::snprintf(hctx.today_trip_str, sizeof(hctx.today_trip_str), "18.4 km");
    std::snprintf(hctx.today_time_str, sizeof(hctx.today_time_str), "0h 32m");
    std::snprintf(hctx.odo_str, sizeof(hctx.odo_str), "1234 km");
    writeBlob(cPath, &hctx, sizeof(hctx));

    assert(rdr.poll(s, 5000));
    assert(s.home_toolbar_state == 9);
    assert(s.home_info_group == 2);
    assert(s.music_playing == 1);
    assert(s.phone_connected == 1);
    char qtxt[64];
    assert(hk_telem::Reader::queryString(s, "home.tab_name", nullptr, qtxt, sizeof(qtxt)) &&
           std::strcmp(qtxt, "music") == 0);
    assert(hk_telem::Reader::queryString(s, "home.info_group_name", nullptr, qtxt, sizeof(qtxt)) &&
           std::strcmp(qtxt, "tire") == 0);
    assert(hk_telem::Reader::queryString(s, "music.title", nullptr, qtxt, sizeof(qtxt)) &&
           std::strcmp(qtxt, "Night Cruise") == 0);
    assert(hk_telem::Reader::queryString(s, "trip.today_km", nullptr, qtxt, sizeof(qtxt)) &&
           std::strcmp(qtxt, "18.4 km") == 0);

    ::unlink(vPath);
    ::unlink(pPath);
    ::unlink(dPath);
    ::unlink(cPath);
    std::printf("PASS test_telemetry (v0.11.0 HkHomeCtxShm + AE5i ctrl temp gate + Purser fusion)\n");
    return 0;
}
