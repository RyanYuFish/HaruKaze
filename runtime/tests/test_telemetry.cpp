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

    // 6. v0.11.9: native charging time/power & English language propagation
    {
        HkVehicleShm cv = fullVeh;
        cv.seq += 2;
        cv.flags &= ~HK_VFLAG_PLATFORM_AE7;
        cv.bike_type = 0x10;
        cv.power_w = 0.0f;
        uint16_t rawMinInvalid = 0x03FFu;
        std::memcpy(&cv.raw_vi3[15], &rawMinInvalid, 2);
        uint16_t rawChgAe5 = 31240u; // 1240 W
        std::memcpy(&cv.raw_charger[6], &rawChgAe5, 2);
        writeBlob(vPath, &cv, sizeof(cv));
        hk_telem::Snapshot cs{};
        assert(rdr.poll(cs, 5100));
        assert(cs.has_charge_remain == 0u);
        assert(!hk_telem::Reader::queryString(cs, "charge.remain_str", nullptr, qtxt, sizeof(qtxt)));
        assert(approx(cs.charge_power_w, 1240.0f, 1.0f));
        assert(hk_telem::Reader::queryNumber(cs, "charge.power_kw", qv) && approx(qv, 1.24f, 0.01f));

        cv.seq += 2;
        cv.flags |= HK_VFLAG_PLATFORM_AE7;
        uint16_t rawMin85 = 85u;
        std::memcpy(&cv.raw_vi3[15], &rawMin85, 2);
        uint16_t rawChgAe7 = 1500u; // 1500 W direct
        std::memcpy(&cv.raw_charger[6], &rawChgAe7, 2);
        writeBlob(vPath, &cv, sizeof(cv));
        assert(rdr.poll(cs, 5200));
        assert(cs.has_charge_remain == 1u && cs.charge_remain_min == 85u);
        assert(hk_telem::Reader::queryString(cs, "charge.remain_str", nullptr, qtxt, sizeof(qtxt)) &&
               std::strcmp(qtxt, "1h 25m") == 0);
        assert(approx(cs.charge_power_w, 1500.0f, 1.0f));

        // 45 min + fallback V*I when charger word, power_w, and Purser are absent
        ::unlink(pPath);
        hk_telem::Reader noPurser(vPath, "/tmp/test-hk-purser-none.shm", dPath, cPath);
        cv.seq += 2;
        uint16_t rawMin45 = 45u;
        std::memcpy(&cv.raw_vi3[15], &rawMin45, 2);
        uint16_t rawZero = 0u;
        std::memcpy(&cv.raw_charger[6], &rawZero, 2);
        cv.power_w = 0.0f;
        cv.pack_voltage_v = 74.0f;
        cv.pack_current_a = -15.0f;
        writeBlob(vPath, &cv, sizeof(cv));
        assert(noPurser.poll(cs, 5300));
        assert(hk_telem::Reader::queryString(cs, "charge.remain_str", nullptr, qtxt, sizeof(qtxt)) &&
               std::strcmp(qtxt, "45m") == 0);
        assert(approx(cs.charge_power_w, 1110.0f, 2.0f));

        // Language EN + call_log label + empty music fallbacks
        hctx.seq += 2;
        hctx.toolbar_state = 4u; // call_log
        hctx.reserved[1] = 1u;   // English
        hctx.music_title[0] = '\0';
        hctx.music_artist[0] = '\0';
        hctx.phone_connected = 1u;
        writeBlob(cPath, &hctx, sizeof(hctx));
        assert(rdr.poll(cs, 5400));
        assert(cs.home_lang_en == 1u);
        assert(hk_telem::Reader::queryString(cs, "home.lang", nullptr, qtxt, sizeof(qtxt)) &&
               std::strcmp(qtxt, "en") == 0);
        assert(hk_telem::Reader::queryString(cs, "home.tab_label", nullptr, qtxt, sizeof(qtxt)) &&
               std::strcmp(qtxt, "Recents") == 0);
        assert(!hk_telem::Reader::queryString(cs, "music.title", nullptr, qtxt, sizeof(qtxt)) &&
               std::strcmp(qtxt, "Not Playing") == 0);
        assert(!hk_telem::Reader::queryString(cs, "music.artist", nullptr, qtxt, sizeof(qtxt)) &&
               std::strcmp(qtxt, "BT Music") == 0);

        // 7. v0.11.10: tire unit sync (kPa/bar/psi, C/F), poisoned trip scrub, time unit normalization
        cv.seq += 2;
        cv.front_tire_kpa = 200; cv.front_tire_c = 28;
        cv.rear_tire_kpa = 230; cv.rear_tire_c = 31;
        cv.trip_distance_km = 12.34;
        cv.trip_energy_wh = 456.0;
        cv.trip_wh_per_km = 36.9f;
        cv.valid_mask |= hk_telem::HAS_FRONT_TIRE | hk_telem::HAS_REAR_TIRE;
        writeBlob(vPath, &cv, sizeof(cv));
        std::snprintf(hctx.trip1_str, sizeof(hctx.trip1_str), "200 kPa");
        std::snprintf(hctx.today_trip_str, sizeof(hctx.today_trip_str), "200 kPa");
        std::snprintf(hctx.today_avg_str, sizeof(hctx.today_avg_str), "230 kPa");
        std::snprintf(hctx.today_time_str, sizeof(hctx.today_time_str), "0:15");
        hctx.seq += 2;
        hctx.reserved[1] = 0u; // zh
        hctx.reserved[2] = 0u; // unknown -> default kPa
        hctx.reserved[3] = 0u; // C
        writeBlob(cPath, &hctx, sizeof(hctx));
        assert(noPurser.poll(cs, 5500));
        assert(hk_telem::Reader::queryString(cs, "tire.front_pressure_str", "%s", qtxt, sizeof(qtxt)) &&
               std::strcmp(qtxt, "200 kPa") == 0);
        assert(hk_telem::Reader::queryString(cs, "tire.front_temp_str", "%s", qtxt, sizeof(qtxt)) &&
               std::strcmp(qtxt, "28\xC2\xB0""C") == 0);
        assert(hk_telem::Reader::queryString(cs, "trip.trip1_km", "%s", qtxt, sizeof(qtxt)) &&
               std::strcmp(qtxt, "12.34 km") == 0);
        assert(hk_telem::Reader::queryString(cs, "trip.today_km", "%s", qtxt, sizeof(qtxt)) &&
               std::strcmp(qtxt, "12.3 km") == 0);
        assert(hk_telem::Reader::queryString(cs, "trip.today_avg", "%s", qtxt, sizeof(qtxt)) &&
               std::strcmp(qtxt, "36.9 Wh/km") == 0);
        assert(hk_telem::Reader::queryString(cs, "trip.today_time", "%s", qtxt, sizeof(qtxt)) &&
               std::strcmp(qtxt, "15min") == 0);

        hctx.seq += 2;
        hctx.reserved[1] = 1u; // en
        hctx.reserved[2] = 1u; // bar
        hctx.reserved[3] = 1u; // F
        std::snprintf(hctx.today_time_str, sizeof(hctx.today_time_str), "1:05");
        writeBlob(cPath, &hctx, sizeof(hctx));
        assert(noPurser.poll(cs, 5600));
        assert(hk_telem::Reader::queryString(cs, "tire.front_pressure_str", "%s", qtxt, sizeof(qtxt)) &&
               std::strcmp(qtxt, "2.00 bar") == 0);
        assert(hk_telem::Reader::queryString(cs, "tire.front_temp_str", "%s", qtxt, sizeof(qtxt)) &&
               std::strcmp(qtxt, "82\xC2\xB0""F") == 0);
        assert(hk_telem::Reader::queryString(cs, "trip.today_time", "%s", qtxt, sizeof(qtxt)) &&
               std::strcmp(qtxt, "1h 05m") == 0);

        hctx.seq += 2;
        hctx.reserved[2] = 3u; // psi
        std::snprintf(hctx.today_time_str, sizeof(hctx.today_time_str), "18");
        writeBlob(cPath, &hctx, sizeof(hctx));
        assert(noPurser.poll(cs, 5700));
        assert(hk_telem::Reader::queryString(cs, "tire.front_pressure_str", "%s", qtxt, sizeof(qtxt)) &&
               std::strcmp(qtxt, "29 psi") == 0);
        assert(hk_telem::Reader::queryString(cs, "trip.today_time", "%s", qtxt, sizeof(qtxt)) &&
               std::strcmp(qtxt, "18m") == 0);

        // 8. v0.11.11: tb==8 (DashTheme01::showCallLog branch 2) -> call_log, NOT home;
        //    plus native TripInfo_2 fallback when home context strings are empty.
        hctx.seq += 2;
        hctx.toolbar_state = 8u;
        hctx.reserved[1] = 0u; // zh
        hctx.today_trip_str[0] = '\0';
        hctx.today_energy_str[0] = '\0';
        hctx.today_avg_str[0] = '\0';
        hctx.today_time_str[0] = '\0';
        writeBlob(cPath, &hctx, sizeof(hctx));
        cv.seq += 2;
        cv.raw_trip2[0] = 245;  // 24.5 km
        cv.raw_trip2[2] = 400;  // 40.0 Wh/km
        cv.raw_trip2[4] = 1;    // 1 h
        cv.raw_trip2[5] = 12;   // 12 min
        writeBlob(vPath, &cv, sizeof(cv));
        assert(noPurser.poll(cs, 5800));
        assert(hk_telem::Reader::queryString(cs, "home.tab_name", nullptr, qtxt, sizeof(qtxt)) &&
               std::strcmp(qtxt, "call_log") == 0);
        assert(hk_telem::Reader::queryString(cs, "home.tab_label", nullptr, qtxt, sizeof(qtxt)) &&
               std::strcmp(qtxt, "\xE9\x80\x9A\xE8\xAF\x9D\xE8\xAE\xB0\xE5\xBD\x95") == 0);
        assert(hk_telem::Reader::queryString(cs, "trip.today_km", "%s", qtxt, sizeof(qtxt)) &&
               std::strcmp(qtxt, "24.5 km") == 0);
        assert(hk_telem::Reader::queryString(cs, "trip.today_avg", "%s", qtxt, sizeof(qtxt)) &&
               std::strcmp(qtxt, "40.0 Wh/km") == 0);
        assert(hk_telem::Reader::queryString(cs, "trip.today_kwh", "%s", qtxt, sizeof(qtxt)) &&
               std::strcmp(qtxt, "0.98 kWh") == 0);
        assert(hk_telem::Reader::queryString(cs, "trip.today_time", "%s", qtxt, sizeof(qtxt)) &&
               std::strcmp(qtxt, "1h 12min") == 0);
        hctx.seq += 2;
        hctx.reserved[1] = 1u; // en
        writeBlob(cPath, &hctx, sizeof(hctx));
        assert(noPurser.poll(cs, 5900));
        assert(hk_telem::Reader::queryString(cs, "home.tab_label", nullptr, qtxt, sizeof(qtxt)) &&
               std::strcmp(qtxt, "Recents") == 0);
        assert(hk_telem::Reader::queryString(cs, "trip.today_time", "%s", qtxt, sizeof(qtxt)) &&
               std::strcmp(qtxt, "1h 12m") == 0);

        // 9. v0.11.12: music playback progress/timestamps + cruise control mapping
        hctx.seq += 2;
        hctx.music_playing = 1u;
        hctx.music_has_time = 1u;
        hctx.music_cur_s = 84u;  // 01:24
        hctx.music_tot_s = 228u; // 03:48
        std::snprintf(hctx.cruise_str, sizeof(hctx.cruise_str), "45 km/h");
        writeBlob(cPath, &hctx, sizeof(hctx));
        cv.seq += 2;
        cv.flags |= HK_VFLAG_CRUISE;
        writeBlob(vPath, &cv, sizeof(cv));
        assert(noPurser.poll(cs, 6000));
        assert(hk_telem::Reader::queryNumber(cs, "music.progress", qv) && approx(qv, 36.84f, 0.2f));
        assert(hk_telem::Reader::queryString(cs, "music.cur_time", "%s", qtxt, sizeof(qtxt)) &&
               std::strcmp(qtxt, "01:24") == 0);
        assert(hk_telem::Reader::queryString(cs, "music.tot_time", "%s", qtxt, sizeof(qtxt)) &&
               std::strcmp(qtxt, "03:48") == 0);
        assert(hk_telem::Reader::queryNumber(cs, "drive.cruise", qv) && approx(qv, 1.0f));
        assert(hk_telem::Reader::queryString(cs, "drive.cruise_state", nullptr, qtxt, sizeof(qtxt)) &&
               std::strcmp(qtxt, "ON") == 0);
        assert(hk_telem::Reader::queryString(cs, "drive.cruise_speed", "%s", qtxt, sizeof(qtxt)) &&
               std::strcmp(qtxt, "45 km/h") == 0);

        cv.seq += 2;
        cv.flags &= ~HK_VFLAG_CRUISE;
        writeBlob(vPath, &cv, sizeof(cv));
        assert(noPurser.poll(cs, 6100));
        assert(hk_telem::Reader::queryString(cs, "drive.cruise_state", nullptr, qtxt, sizeof(qtxt)) &&
               std::strcmp(qtxt, "OFF") == 0);
        assert(!hk_telem::Reader::queryString(cs, "drive.cruise_speed", "%s", qtxt, sizeof(qtxt)) &&
               qtxt[0] == '\0');
    }

    ::unlink(vPath);
    ::unlink(pPath);
    ::unlink(dPath);
    ::unlink(cPath);
    std::printf("PASS test_telemetry (v0.11.12: music progress + cruise mapping + tb=8 call_log + TripInfo_2 + tire units)\n");
    return 0;
}
