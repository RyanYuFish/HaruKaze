#ifndef HK_VEHICLE_COLLECTOR_H
#define HK_VEHICLE_COLLECTOR_H

#include "hk_vehicle_shm.h"
#include "hk_bridge_shm.h"

#include <QtCore/qcoreapplication.h>
#include <QtCore/qobject.h>
#include <QtCore/qthread.h>

#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <sys/resource.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace hk_veh {

typedef void     (*FnSret)(void *sret, void *self);
typedef int      (*FnScalarInt)(void *self);
typedef uint8_t  (*FnScalarU8)(void *self);
typedef uint32_t (*FnScalarU32)(void *self);

class Collector : public QObject
{
public:
    explicit Collector(QObject *parent)
        : QObject(parent)
    {
        memset(&cal_, 0, sizeof(cal_));
        hk_ecu_cal_apply_preset(&cal_, HK_CAL_APT_DUAL);
        lastResetTripSeq_ = cal_.reset_trip_seq;
        initShm();
        resolveSymbols();
        pthread_mutex_init(&mtx_, nullptr);
        pthread_cond_init(&cv_, nullptr);
        threadStarted_ = (pthread_create(&writerThread_, nullptr, &Collector::writerMain, this) == 0);
        timerId_ = startTimer(100); // 10 Hz steady sampling on Launcher main thread
    }

    ~Collector() override
    {
        if (timerId_) killTimer(timerId_);
        if (threadStarted_) {
            pthread_mutex_lock(&mtx_);
            stop_ = true;
            pthread_cond_signal(&cv_);
            pthread_mutex_unlock(&mtx_);
            pthread_join(writerThread_, nullptr);
            threadStarted_ = false;
        }
        pthread_cond_destroy(&cv_);
        pthread_mutex_destroy(&mtx_);
        if (shm_) {
            ::munmap(shm_, sizeof(HkVehicleShm));
            shm_ = nullptr;
        }
        if (dlHandle_ && dlHandle_ != RTLD_DEFAULT) {
            ::dlclose(dlHandle_);
            dlHandle_ = nullptr;
        }
    }

protected:
    void timerEvent(QTimerEvent *) override
    {
        if (!shm_) return;
        // 500 ms hot reload of the shared calibration block from tmpfs (zero NAND I/O).
        if ((++tickCount_ % 5u) == 0u) {
            HkEcuCalConfig latest = cal_;
            if (hk_ecu_cal_load_shm(&latest)) {
                cal_ = latest;
                if (cal_.reset_trip_seq != lastResetTripSeq_) {
                    lastResetTripSeq_ = cal_.reset_trip_seq;
                    resetTripAccumulation();
                }
            }
        }
        if (!symsReady_ && (++resolveRetry_ % 10u) == 0u) {
            resolveSymbols();
        }
        void *self = (mInstancePtr_ && *mInstancePtr_) ? *mInstancePtr_ : nullptr;
        if (!symsReady_ || !self) return;

        // Generous 64-byte aligned scratch buffer prevents stack overflow across FW variants
        union Scratch {
            uint64_t align64[8];
            int32_t  i32[16];
            uint32_t u32[16];
            uint8_t  u8[64];
        };

        Scratch vi1{}, vi2{}, vi3{}, lamp{}, batt{}, tripTot{}, trip1{}, tire{}, sys{}, chg{}, pilot{};
        if (fnVi1_)     fnVi1_(&vi1, self);
        if (fnVi2_)     fnVi2_(&vi2, self);
        if (fnVi3_)     fnVi3_(&vi3, self);
        if (fnLamp_)    fnLamp_(&lamp, self);
        if (fnBatt_)    fnBatt_(&batt, self);
        if (fnTripTot_) fnTripTot_(&tripTot, self);
        if (fnTrip1_)   fnTrip1_(&trip1, self);
        if (fnTire_)    fnTire_(&tire, self);
        if (fnSys_)     fnSys_(&sys, self);
        if (fnChg_)     fnChg_(&chg, self);
        if (fnPilot_)   fnPilot_(&pilot, self);

        const int32_t pwrOn   = fnPwrOn_   ? fnPwrOn_(self)   : 0;
        const int32_t accStat = fnAccStat_ ? fnAccStat_(self) : 0;
        const uint8_t cfride  = fnCfRide_  ? fnCfRide_(self)  : 0;
        const uint8_t batType = fnBatType_ ? static_cast<uint8_t>(fnBatType_(self) & 0x3u) : 0;

        const uint64_t nowMs = hk_monotonic_ms();
        const double dtSec = (lastSampleMs_ > 0 && nowMs > lastSampleMs_ && (nowMs - lastSampleMs_) < 2000ULL)
                           ? static_cast<double>(nowMs - lastSampleMs_) / 1000.0
                           : 0.0;
        lastSampleMs_ = nowMs;

        // --- Decode primary fields (verified against SW.1.01.15 libmcucommodule.so rx handlers) ---
        // mcucom_rx_vehicle_info1_handle @0x36cb0 (payload 20 B -> this+0x0c..0x24):
        //   i32[0] = [0..3]  WHEEL_SPD (0.1 km/h units)
        //   i32[1] = [4..7]  INSTANT_ELEC_CONSUME: display W = raw*0.1 - 30000 (zero 300000)
        //   i32[2] = [8..11] A-path power raw (100*num/den+300000, same zero/scale)
        //   i32[4] = [12..15] ENGINE_RPM
        //   i32[5]/[6] = water temp vector {status, value}: raw -48 C, fault raw -1/-2 -> {1,0}/{2,0}
        const int32_t speedRaw = vi1.i32[0];
        const float rawSpeedKmh = (speedRaw > 0 && speedRaw < 30000)
                                ? static_cast<float>(speedRaw) * 0.1f : 0.0f;
        const float speedKmh   = rawSpeedKmh * cal_.speed_scale;
        const float rawPowerW  = static_cast<float>(vi1.i32[1]) * 0.1f - 30000.0f;
        const int32_t rpm      = vi1.i32[4];
        const int16_t ctrlTempC = (vi1.i32[5] == 0) ? static_cast<int16_t>(vi1.i32[6]) : 0;

        // mcucom_rx_vehicle_info2_handle @0x376a8:
        //   [0..3] remaind_fuel, [4] gear (1=P, 3=D), [5] auto_hold,
        //   [8..11] remind_milage (km), [12..15] batt_12v (mV), [16..19] ambTemp
        int32_t rangeRaw = 0, batt12vMv = 0;
        memcpy(&rangeRaw,  &vi2.u8[8],  4);
        memcpy(&batt12vMv, &vi2.u8[12], 4);

        // mcucom_rx_indicator_lamp_handle@0x? bit layout (docs/EMULATION §41/§44):
        //   byte4 bit7..6 = EV_READY, byte4 bit5..4 = sideStand,
        //   byte5 bit7..6 = CruiseControl, byte7 bit1..0 = downhill (H gear),
        //   byte8 bit5..4 = charging, byte8 bit7..6 = electricity_connect
        const uint8_t lampB4  = reinterpret_cast<const uint8_t *>(lamp.u32)[4];
        const uint8_t lampB5  = reinterpret_cast<const uint8_t *>(lamp.u32)[5];
        const uint8_t lampB7  = reinterpret_cast<const uint8_t *>(lamp.u32)[7];
        const uint8_t lampB8  = reinterpret_cast<const uint8_t *>(lamp.u32)[8];
        const uint8_t lampB12 = reinterpret_cast<const uint8_t *>(lamp.u32)[12];

        const bool isReady   = ((lampB4 & 0xC0u) != 0u);
        const bool isReverse = ((lampB12 & 0x0Cu) != 0u);
        const bool isHold    = ((lampB7 & 0x03u) != 0u) || (vi2.u8[5] != 0u);
        const bool isCharging = (lampB8 & 0x30u) != 0u;
        uint8_t gear = 0; // 0=P, 1=H, 2=D, 3=R
        if (isReverse) gear = 3;
        else if (isHold) gear = 1;
        else if (vi2.u8[4] == 3 || cfride != 0 || isReady) gear = 2;
        const float powerW = hk_ecu_cal_compute_power_w(&cal_, rawPowerW, gear, speedKmh, isCharging);

        // mcucom_rx_vehicle_info3_handle @0x37318 (20 B -> this+0x40..0x53):
        //   [0] driving_mode (Qt enum), [1] drive_mode (0 Assist/1 Eco/2 Street/3 Sport),
        //   [2] battery %, [3] motor_temp (display = raw - 40), [4..5] angle,
        //   [6..7] power_num, [8] power_100, [9..10] battery_temp (display = (raw-400)/10),
        //   [11..12] power_batt_voltage (0.1 V), [13..14] power_batt_current (raw*0.1 - 1000 A),
        //   [15..16] charging_time (min)
        const uint8_t rideMode  = static_cast<uint8_t>(vi3.u8[0] & 0x03u);
        int16_t socPct = 0;
        if (vi3.u8[2] > 0 && vi3.u8[2] <= 100) socPct = static_cast<int16_t>(vi3.u8[2]);
        else if (batt.u8[0] <= 100) socPct = static_cast<int16_t>(batt.u8[0]);
        const uint8_t motorRaw  = vi3.u8[3];
        const int16_t motorTemp = (motorRaw == 0xFFu) ? 0 : static_cast<int16_t>(motorRaw) - 40;

        uint16_t rawVolt10 = 0, rawCurr10 = 0, rawBattTemp = 0;
        memcpy(&rawVolt10,    &vi3.u8[11], 2);
        memcpy(&rawCurr10,    &vi3.u8[13], 2);
        memcpy(&rawBattTemp,  &vi3.u8[9],  2);
        const float rawVoltV = (rawVolt10 != 0u && rawVolt10 != 0xFFFFu)
                             ? static_cast<float>(rawVolt10) * 0.1f : 0.0f;
        const float packVoltV = rawVoltV * cal_.volt_scale;
        const float packTempC = (rawBattTemp == 0xFFFFu)
                              ? 0.0f : (static_cast<float>(rawBattTemp) - 400.0f) * 0.1f;
        float rawCurrA = 0.0f;
        if (rawCurr10 != 0u && rawCurr10 != 0xFFFFu) {
            rawCurrA = static_cast<float>(rawCurr10) * 0.1f - 1000.0f;
        }
        bool currEst = false;
        const float packCurrA = hk_ecu_cal_compute_current_a(&cal_, rawCurrA, powerW, packVoltV, &currEst);

        uint32_t flags = HK_VFLAG_VALID;
        if (pwrOn != 0) flags |= HK_VFLAG_KL15_ON;
        if (isReady)    flags |= HK_VFLAG_READY;
        if (cfride)     flags |= HK_VFLAG_RIDING;
        if (reinterpret_cast<const uint8_t *>(lamp.u32)[3]) flags |= HK_VFLAG_TCS_ACTIVE;
        if (reinterpret_cast<const uint8_t *>(lamp.u32)[1]) flags |= HK_VFLAG_ABS_FAULT;
        if ((lampB5 & 0xC0u) || accStat) flags |= HK_VFLAG_CRUISE;
        if (isHold)     flags |= HK_VFLAG_AUTO_HOLD;
        if (lampB4 & 0x30u) flags |= HK_VFLAG_SIDE_STAND;
        if (isCharging)   flags |= HK_VFLAG_CHARGING;
        if (powerW < -10.0f) flags |= HK_VFLAG_REGEN_ACTIVE;
        if (currEst)    flags |= HK_VFLAG_CURR_ESTIMATED;
        flags |= HK_VFLAG_ECU_CAL_APPLIED;

        // --- Continuous session integration ---
        if (dtSec > 0.0) {
            if (speedKmh > 0.1f) {
                tripDistKm_ += static_cast<double>(speedKmh) * (dtSec / 3600.0);
                movingSec_  += dtSec;
            }
            if (powerW > 0.0f) {
                tripEnergyWh_ += static_cast<double>(powerW) * (dtSec / 3600.0);
            } else if (powerW < 0.0f) {
                regenEnergyWh_ += static_cast<double>(-powerW) * (dtSec / 3600.0);
            }
        }
        if (speedKmh > maxSpeedKmh_) maxSpeedKmh_ = speedKmh;
        const float powerKw = powerW * 0.001f;
        if (powerKw > maxPowerKw_) maxPowerKw_ = powerKw;
        if (packCurrA > maxBusCurrA_) maxBusCurrA_ = packCurrA;

        // --- Seqlock write into /tmp/hk-vehicle.shm ---
        const uint32_t nextSeq = (shm_->seq + 1u) | 1u;
        shm_->seq = nextSeq;
        __sync_synchronize();

        shm_->flags           = flags;
        shm_->mono_ms         = nowMs;
        const uint32_t sc     = ++sampleCount_;
        shm_->sample_count    = sc;
        shm_->gear            = gear;
        shm_->ride_mode       = rideMode;
        shm_->bike_type       = static_cast<uint8_t>((sys.u32[0] >> 9) & 0xFu);
        shm_->battery_type    = batType;

        shm_->speed_kmh       = speedKmh;
        shm_->power_w         = powerW;
        shm_->rpm             = rpm;
        shm_->throttle_raw    = 0; // AE5i 1.01.15 vi1 has no throttle field
        shm_->motor_temp_c    = motorTemp;
        shm_->ctrl_temp_c     = ctrlTempC;

        shm_->pack_voltage_v  = packVoltV;
        shm_->pack_current_a  = packCurrA;
        shm_->pack_temp_c     = static_cast<int16_t>(lrintf(packTempC));
        shm_->soc_pct         = socPct;
        shm_->est_range_km    = static_cast<float>(rangeRaw);
        shm_->odo_km          = static_cast<float>(tripTot.i32[0]) * 0.1f;
        shm_->batt_12v_v      = static_cast<float>(batt12vMv) * 0.001f;

        shm_->max_speed_kmh     = maxSpeedKmh_;
        shm_->avg_speed_kmh     = movingSec_ > 1.0 ? static_cast<float>(tripDistKm_ / (movingSec_ / 3600.0)) : 0.0f;
        shm_->max_power_kw      = maxPowerKw_;
        shm_->max_bus_current_a = maxBusCurrA_;
        shm_->trip_distance_km  = tripDistKm_;
        shm_->trip_energy_wh    = tripEnergyWh_;
        shm_->regen_energy_wh   = regenEnergyWh_;
        shm_->trip_wh_per_km    = tripDistKm_ >= 0.05 ? static_cast<float>(tripEnergyWh_ / tripDistKm_) : 0.0f;

        if ((sc % 5u) == 0u) { // 2 Hz waveform ring buffer (60s window)
            const uint16_t idx = shm_->ring_head % HK_VEHICLE_RING_LEN;
            float p10 = powerW * 0.1f;
            if (p10 > 32700.0f) p10 = 32700.0f;
            if (p10 < -32700.0f) p10 = -32700.0f;
            shm_->power_ring_10w[idx] = static_cast<int16_t>(lrintf(p10));
            shm_->speed_ring_10x[idx] = static_cast<uint16_t>(speedKmh > 0.0f ? lrintf(speedKmh * 10.0f) : 0);
            shm_->ring_head = static_cast<uint16_t>((idx + 1u) % HK_VEHICLE_RING_LEN);
            if (shm_->ring_count < HK_VEHICLE_RING_LEN) ++shm_->ring_count;
        }

        memcpy(shm_->raw_vi1,      vi1.i32,     sizeof(shm_->raw_vi1));
        memcpy(shm_->raw_vi2,      vi2.u8,      sizeof(shm_->raw_vi2));
        memcpy(shm_->raw_vi3,      vi3.u8,      sizeof(shm_->raw_vi3));
        memcpy(shm_->raw_lamp,     lamp.u32,    sizeof(shm_->raw_lamp));
        memcpy(shm_->raw_batt,     batt.u8,     sizeof(shm_->raw_batt));
        memcpy(shm_->raw_trip_tot, tripTot.i32, sizeof(shm_->raw_trip_tot));
        memcpy(shm_->raw_trip1,    trip1.i32,   sizeof(shm_->raw_trip1));
        memcpy(shm_->raw_tire,     tire.u8,     sizeof(shm_->raw_tire));
        memcpy(shm_->raw_sys,      sys.u32,     sizeof(shm_->raw_sys));
        memcpy(shm_->raw_charger,  chg.u8,      sizeof(shm_->raw_charger));
        memcpy(shm_->raw_pilot,    pilot.u8,    sizeof(shm_->raw_pilot));
        shm_->raw_power_on = pwrOn;
        shm_->raw_acc_stat = accStat;
        shm_->raw_cfride   = cfride;

        __sync_synchronize();
        shm_->seq = nextSeq + 1u;

        // yaffs2 text snapshot is written by a low-priority background thread, NEVER from
        // this Launcher GUI thread. Gate: first valid sample, or >=2 s since last write AND a
        // substantive change (avoids wearing NAND while parked).
        maybePostTextSnapshot(nowMs, speedKmh, powerW, packVoltV, gear, rideMode, socPct, flags);
    }

private:
    void initShm()
    {
        const int fd = ::open(HK_VEHICLE_SHM_PATH, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
        if (fd < 0) return;
        if (::ftruncate(fd, sizeof(HkVehicleShm)) != 0) {
            ::close(fd);
            return;
        }
        void *m = ::mmap(nullptr, sizeof(HkVehicleShm), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        ::close(fd);
        if (m == MAP_FAILED) return;
        shm_ = static_cast<HkVehicleShm *>(m);
        memset(shm_, 0, sizeof(HkVehicleShm));
        shm_->magic   = HK_VEHICLE_SHM_MAGIC;
        shm_->version = HK_VEHICLE_SHM_VER;
        __sync_synchronize();
    }

    void *lookupSym(const char *name)
    {
        if (dlHandle_ && dlHandle_ != RTLD_DEFAULT) {
            if (void *p = ::dlsym(dlHandle_, name)) return p;
        }
        return ::dlsym(RTLD_DEFAULT, name);
    }

    void resolveSymbols()
    {
        if (!dlHandle_) {
            const char *kPaths[] = {
                "/application/lib/module/default/libmcucommodule.so",
                "/application/lib/module/libmcucommodule.so",
                "libmcucommodule.so"
            };
            for (size_t i = 0; i < sizeof(kPaths) / sizeof(kPaths[0]); ++i) {
                dlHandle_ = ::dlopen(kPaths[i], RTLD_LAZY | RTLD_NOLOAD);
                if (dlHandle_) break;
            }
            if (!dlHandle_) dlHandle_ = RTLD_DEFAULT;
        }

        mInstancePtr_ = reinterpret_cast<void **>(lookupSym("_ZN12MCUCOMModule10m_InstanceE"));
        fnVi1_     = reinterpret_cast<FnSret>(lookupSym("_ZN12MCUCOMModule24mcucom_get_vehicle_info1Ev"));
        fnVi2_     = reinterpret_cast<FnSret>(lookupSym("_ZN12MCUCOMModule24mcucom_get_vehicle_info2Ev"));
        fnVi3_     = reinterpret_cast<FnSret>(lookupSym("_ZN12MCUCOMModule24mcucom_get_vehicle_info3Ev"));
        fnLamp_    = reinterpret_cast<FnSret>(lookupSym("_ZN12MCUCOMModule25mcucom_get_indicator_lampEv"));
        fnBatt_    = reinterpret_cast<FnSret>(lookupSym("_ZN12MCUCOMModule24mcucom_get_power_batteryEv"));
        fnTripTot_ = reinterpret_cast<FnSret>(lookupSym("_ZN12MCUCOMModule25mcucom_get_TripInfo_totalEv"));
        fnTrip1_   = reinterpret_cast<FnSret>(lookupSym("_ZN12MCUCOMModule21mcucom_get_TripInfo_1Ev"));
        fnTire_    = reinterpret_cast<FnSret>(lookupSym("_ZN12MCUCOMModule19mcucom_get_tireInfoEv"));
        fnSys_     = reinterpret_cast<FnSret>(lookupSym("_ZN12MCUCOMModule19mcucom_get_sysStateEv"));
        fnChg_     = reinterpret_cast<FnSret>(lookupSym("_ZN12MCUCOMModule25mcucom_get_NowChargerDataEv"));
        fnPilot_   = reinterpret_cast<FnSret>(lookupSym("_ZN12MCUCOMModule29mcucom_get_pilotlight_and_popEv"));

        fnPwrOn_   = reinterpret_cast<FnScalarInt>(lookupSym("_ZN12MCUCOMModule30mcucom_get_PowerONandOFFStatusEv"));
        fnAccStat_ = reinterpret_cast<FnScalarInt>(lookupSym("_ZN12MCUCOMModule19mcucom_get_ACC_statEv"));
        fnCfRide_  = reinterpret_cast<FnScalarU8>(lookupSym("_ZN12MCUCOMModule17mcucom_get_cfrideEv"));
        fnBatType_ = reinterpret_cast<FnScalarU32>(lookupSym("_ZN12MCUCOMModule22mcucom_get_BatteryTypeEv"));

        symsReady_ = (mInstancePtr_ != nullptr && fnVi1_ != nullptr && fnBatt_ != nullptr);
    }

    void maybePostTextSnapshot(uint64_t nowMs, float spd, float pwr, float volt,
                               uint8_t gear, uint8_t ride, int16_t soc, uint32_t flags)
    {
        if (!threadStarted_ || !shm_) return;
        bool post = false;
        if (!firstTxtWritten_) {
            post = true;
        } else if (nowMs - lastTxtMs_ >= 2000ULL) {
            post = (gear != lastGear_) || (ride != lastRide_) || (soc != lastSoc_) ||
                   (flags != lastFlags_) ||
                   fabsf(spd - lastSpd_) >= 0.2f || fabsf(pwr - lastPwr_) >= 15.0f ||
                   fabsf(volt - lastVolt_) >= 0.2f;
        }
        if (!post) return;
        firstTxtWritten_ = true;
        lastTxtMs_ = nowMs;
        lastGear_ = gear; lastRide_ = ride; lastSoc_ = soc; lastFlags_ = flags;
        lastSpd_ = spd; lastPwr_ = pwr; lastVolt_ = volt;

        pthread_mutex_lock(&mtx_);
        memcpy(&pending_, shm_, sizeof(HkVehicleShm)); // seqlock write already completed
        pendingValid_ = true;
        pthread_cond_signal(&cv_);
        pthread_mutex_unlock(&mtx_);
    }

    static void *writerMain(void *arg)
    {
        Collector *self = static_cast<Collector *>(arg);
        sigset_t mask;
        sigfillset(&mask);
        pthread_sigmask(SIG_BLOCK, &mask, nullptr); // signals only reach Launcher's main thread
        ::setpriority(PRIO_PROCESS, 0, 10);
        // Load persisted ECU calibration once from NAND on this low-priority worker,
        // never from the Launcher GUI thread.
        HkEcuCalConfig initCal;
        memset(&initCal, 0, sizeof(initCal));
        hk_ecu_cal_load_nand(&initCal);
        hk_ecu_cal_write_shm(&initCal);
        HkVehicleShm local;
        for (;;) {
            pthread_mutex_lock(&self->mtx_);
            while (!self->pendingValid_ && !self->stop_) pthread_cond_wait(&self->cv_, &self->mtx_);
            if (self->stop_) { pthread_mutex_unlock(&self->mtx_); break; }
            memcpy(&local, &self->pending_, sizeof(HkVehicleShm));
            self->pendingValid_ = false;
            pthread_mutex_unlock(&self->mtx_);
            hk_vehicle_write_txt_atomic(&local); // may block on yaffs2 GC: harmless here
        }
        return nullptr;
    }

    void resetTripAccumulation()
    {
        maxSpeedKmh_ = 0.0f;
        maxPowerKw_ = 0.0f;
        maxBusCurrA_ = 0.0f;
        tripDistKm_ = 0.0;
        tripEnergyWh_ = 0.0;
        regenEnergyWh_ = 0.0;
        movingSec_ = 0.0;
    }

    pthread_t writerThread_;
    pthread_mutex_t mtx_;
    pthread_cond_t cv_;
    bool threadStarted_ = false;
    bool stop_ = false;
    bool pendingValid_ = false;
    HkVehicleShm pending_;
    bool firstTxtWritten_ = false;
    uint64_t lastTxtMs_ = 0;
    uint8_t lastGear_ = 0, lastRide_ = 0;
    int16_t lastSoc_ = 0;
    uint32_t lastFlags_ = 0;
    float lastSpd_ = 0.f, lastPwr_ = 0.f, lastVolt_ = 0.f;

    HkVehicleShm *shm_ = nullptr;
    void *dlHandle_ = nullptr;
    void **mInstancePtr_ = nullptr;
    bool symsReady_ = false;
    uint32_t resolveRetry_ = 0;
    int timerId_ = 0;

    FnSret fnVi1_ = nullptr, fnVi2_ = nullptr, fnVi3_ = nullptr;
    FnSret fnLamp_ = nullptr, fnBatt_ = nullptr, fnTripTot_ = nullptr;
    FnSret fnTrip1_ = nullptr, fnTire_ = nullptr, fnSys_ = nullptr;
    FnSret fnChg_ = nullptr, fnPilot_ = nullptr;
    FnScalarInt fnPwrOn_ = nullptr, fnAccStat_ = nullptr;
    FnScalarU8  fnCfRide_ = nullptr;
    FnScalarU32 fnBatType_ = nullptr;

    HkEcuCalConfig cal_;
    uint32_t lastResetTripSeq_ = 0;
    uint32_t tickCount_ = 0;
    uint64_t lastSampleMs_ = 0;
    uint32_t sampleCount_ = 0;
    float  maxSpeedKmh_ = 0.0f;
    float  maxPowerKw_  = 0.0f;
    float  maxBusCurrA_ = 0.0f;
    double tripDistKm_   = 0.0;
    double tripEnergyWh_ = 0.0;
    double regenEnergyWh_= 0.0;
    double movingSec_    = 0.0;
};

static Collector *g_collector = nullptr;

inline void ensureStarted()
{
    if (g_collector) return;
    QCoreApplication *app = QCoreApplication::instance();
    if (!app || QThread::currentThread() != app->thread()) return;
    g_collector = new Collector(app);
}

} // namespace hk_veh

#endif /* HK_VEHICLE_COLLECTOR_H */