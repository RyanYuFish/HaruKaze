#ifndef HK_VEHICLE_COLLECTOR_H
#define HK_VEHICLE_COLLECTOR_H

#include "hk_vehicle_shm.h"
#include "hk_imu_engine.h"
#include "hk_bridge_shm.h"
#include "hk_charge_guard.h"
#include "hk_can_bridge.h"

#include <QtCore/qcoreapplication.h>
#include <QtCore/qobject.h>
#include <QtCore/qthread.h>

#include <dirent.h>
#include <dlfcn.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <sys/resource.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <vector>

namespace hk_veh {

typedef void     (*FnSret)(void *sret, void *self);
typedef int      (*FnScalarInt)(void *self);
typedef uint8_t  (*FnScalarU8)(void *self);
typedef uint32_t (*FnScalarU32)(void *self);
typedef void *   (*FnCfcpGetInstance)();
typedef int      (*FnCfcpSetBytes)(void *self, int propId, int areaId, std::vector<uint8_t> val);
typedef int      (*FnPropGet)(const char *key, char *value, const char *default_value);

static const char *kImuSysfsSensor =
    "/tmp/.hk-legacy-imu-disabled";
static const char *kImuSysfsInit =
    "/sys/devices/virtual/misc/qmi8658/qmi8610/init_imu";

static volatile uint8_t g_homeToolbarState = 12u; /* 0x0c = DashTheme01 drawZeehobar (Home) */
static volatile uint8_t g_homeInfoGroup    = 0u;  /* 0=trip/odo, 1=today, 2=tire */

inline void setHomeToolbarState(uint8_t state)
{
    g_homeToolbarState = state;
}

inline void setHomeInfoGroup(uint8_t group)
{
    g_homeInfoGroup = group % 3u;
}

class Collector : public QObject
{
public:
    explicit Collector(QObject *parent)
        : QObject(parent)
    {
        isAe7_ = hostIsAe7();
        memset(&cal_, 0, sizeof(cal_));
        hk_ecu_cal_apply_preset(&cal_, HK_CAL_STOCK_1X);
        lastResetTripSeq_ = cal_.reset_trip_seq;
        hk_guard_default(&guard_);
        memset(&imuShared_, 0, sizeof(imuShared_));
        resetAe7BleTireDefaults();
        initShm();
        resolveSymbols();
        pthread_mutex_init(&mtx_, nullptr);
        pthread_cond_init(&cv_, nullptr);
        threadStarted_ = (pthread_create(&writerThread_, nullptr, &Collector::writerMain, this) == 0);
        imuStarted_ = false; // Legacy 20 Hz sysfs IMU thread retired; hk_imu::Engine owns IMU.
        timerId_ = startTimer(100); // 10 Hz steady sampling on Launcher main thread
        if (isAe7_) {
            hk_can::ensureInitialized(dlHandle_);
            canTxTimerId_ = startTimer(10); // 100 Hz zero-alloc check for AE7 CAN1 bridge TX
        }
    }

    ~Collector() override
    {
        if (canTxTimerId_) killTimer(canTxTimerId_);
        if (timerId_) killTimer(timerId_);
        if (isAe7_) hk_can::shutdown();
        imuStop_ = 1;
        if (imuStarted_) {
            pthread_join(imuThread_, nullptr);
            imuStarted_ = false;
        }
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
    void timerEvent(QTimerEvent *ev) override
    {
        if (canTxTimerId_ && ev && ev->timerId() == canTxTimerId_) {
            if (isAe7_) hk_can::pollTxFast();
            return;
        }
        if (!shm_) return;
        // 1000 ms hot reload of shared configuration mirrors from tmpfs (zero NAND I/O).
        if ((++tickCount_ % 10u) == 0u) {
            // Before the low-priority writer worker finishes loading NAND config once,
            // keep the constructor default preset (AE7: STOCK_1X, AE5i: APT_DUAL) so a
            // stale /tmp mirror can never apply the wrong platform coefficients early.
            HkEcuCalConfig latest = cal_;
            if (calNandReady_ && hk_ecu_cal_load_shm(&latest)) {
                cal_ = latest;
                if (cal_.reset_trip_seq != lastResetTripSeq_) {
                    lastResetTripSeq_ = cal_.reset_trip_seq;
                    resetTripAccumulation();
                }
            }
            HkGuardConfig g = guard_;
            if (hk_guard_load_shm(&g)) {
                guard_ = g;
                hk_guard::setEnabled(g.charge_guard_enable != 0);
                if (!guardLoaded_) {
                    guardLoaded_ = true;
                    lastFlushSeq_ = g.flush_txt_seq;
                } else if (g.flush_txt_seq != lastFlushSeq_) {
                    lastFlushSeq_ = g.flush_txt_seq;
                    flushTxtRequested_ = true;
                }
            }
            if (!hk_guard::isInstalled()) hk_guard::ensureInstalled();
            if (isAe7_) hk_can::ensureInitialized(dlHandle_);
            if (!isAe7_) {
                HkImuCalConfig imc;
                if (hk_imu_cal_load_shm(&imc)) {
                    const bool firstLoad = !imuCalLoaded_;
                    const bool seqChanged = imuCalLoaded_ && (imc.calibrate_req_seq != lastImuCalSeq_);
                    imuCalLoaded_ = true;
                    lastImuCalSeq_ = imc.calibrate_req_seq;
                    if (imc.raw_g0_valid) {
                        if (seqChanged && imc.calibrated) {
                            sendMcuRawG0(imc.raw_g0);
                            mcuG0ColdSent_ = true;
                        } else if (!mcuG0ColdSent_ && vi2SeenOnline_ && (firstLoad || imc.calibrated)) {
                            sendMcuRawG0(imc.raw_g0);
                            mcuG0ColdSent_ = true;
                        }
                    }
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

        Scratch vi1{}, vi2{}, vi3{}, lamp{}, batt{}, tripTot{}, trip1{}, trip2{}, tire{}, sys{}, chg{}, pilot{};
        if (fnVi1_)     fnVi1_(&vi1, self);
        if (fnVi2_)     fnVi2_(&vi2, self);
        if (!vi2SeenOnline_ && ((vi2.u32[0] | vi2.u32[1] | vi2.u32[2] | vi2.u32[3]) != 0u)) {
            vi2SeenOnline_ = true;
        }
        if (fnVi3_)     fnVi3_(&vi3, self);
        if (fnLamp_)    fnLamp_(&lamp, self);
        if (fnBatt_)    fnBatt_(&batt, self);
        if (fnTripTot_) fnTripTot_(&tripTot, self);
        if (fnTrip1_)   fnTrip1_(&trip1, self);
        if (fnTrip2_)   fnTrip2_(&trip2, self);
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

        // --- Decode primary fields (verified against SW.1.01.15 / AE7 1.00.61 libmcucommodule.so) ---
        const int32_t speedRaw = vi1.i32[0];
        const float rawSpeedKmh = (speedRaw > 0 && speedRaw < 30000)
                                ? static_cast<float>(speedRaw) * 0.1f : 0.0f;
        const float speedKmh   = rawSpeedKmh * cal_.speed_scale;
        // AE7 vi1[1]: 1 W/LSB centered at 30000 (30000 = 0 W, -1 = sentinel -> 0 W).
        // AE5i vi1[1]: 0.1 W/LSB centered at 30000.
        const float rawPowerW  = isAe7_
                               ? ((vi1.i32[1] == -1) ? 0.0f : static_cast<float>(vi1.i32[1] - 30000))
                               : (static_cast<float>(vi1.i32[1]) * 0.1f - 30000.0f);
        const int32_t rpm      = vi1.i32[4];
        const int16_t ctrlTempC = (vi1.i32[5] == 0) ? static_cast<int16_t>(vi1.i32[6]) : 0;

        int32_t rangeRaw = 0, batt12vRaw = 0;
        memcpy(&rangeRaw,    &vi2.u8[8],  4);
        memcpy(&batt12vRaw,  &vi2.u8[12], 4);

        const uint8_t lampB4  = reinterpret_cast<const uint8_t *>(lamp.u32)[4];
        const uint8_t lampB5  = reinterpret_cast<const uint8_t *>(lamp.u32)[5];
        const uint8_t lampB7  = reinterpret_cast<const uint8_t *>(lamp.u32)[7];
        const uint8_t lampB8  = reinterpret_cast<const uint8_t *>(lamp.u32)[8];
        const uint8_t lampB12 = reinterpret_cast<const uint8_t *>(lamp.u32)[12];

        const bool isReady   = ((lampB4 & 0xC0u) != 0u);
        const bool isReverse = ((lampB12 & 0x0Cu) != 0u);
        const bool isHold    = ((lampB7 & 0x03u) != 0u) || (vi2.u8[5] != 0u);
        uint8_t gear = 0; // 0=P, 1=H, 2=D, 3=R
        if (isReverse) gear = 3;
        else if (isHold) gear = 1;
        else if (vi2.u8[4] == 3 || cfride != 0 || isReady) gear = 2;
        const bool ridingOrReady = isReady || cfride != 0 || gear != 0 || rawSpeedKmh > 0.5f;
        if (ridingOrReady) lastRidingMs_ = nowMs;
        const bool suppressCharge = ridingOrReady || (lastRidingMs_ != 0 && nowMs - lastRidingMs_ < 2000ULL);
        const bool chargingField = isAe7_ ? ((lampB8 & 0x30u) != 0u) : ((lampB8 & 0x50u) != 0u);
        const bool isCharging = !suppressCharge && gear == 0 && chargingField;
        float powerW = hk_ecu_cal_compute_power_w(&cal_, rawPowerW, gear, speedKmh, isCharging);

        // Dynamic GOT guard: intercept false charge-page signals while riding and
        // kick the factory ChargeWidget back on the Launcher main thread.
        hk_guard::observeLampByte(lampB8);
        hk_guard::onTick(self, suppressCharge);
        imuSpeedKmh_ = speedKmh;
        imuRidingFlag_ = ridingOrReady ? 1u : 0u;

        // mcucom_rx_vehicle_info3_handle @0x37318 (20 B -> this+0x40..0x53)
        const uint8_t rideMode  = static_cast<uint8_t>(vi3.u8[0] & 0x03u);
        int16_t socPct = 0;
        if (isAe7_) {
            // AE7: power_battery.electricity_all (batt[2]) is authoritative,
            // then vi3[2] battery, then legacy batt[0].
            if (batt.u8[2] > 0 && batt.u8[2] <= 100) socPct = static_cast<int16_t>(batt.u8[2]);
            else if (vi3.u8[2] > 0 && vi3.u8[2] <= 100) socPct = static_cast<int16_t>(vi3.u8[2]);
            else if (batt.u8[0] <= 100) socPct = static_cast<int16_t>(batt.u8[0]);
        } else {
            if (vi3.u8[2] > 0 && vi3.u8[2] <= 100) socPct = static_cast<int16_t>(vi3.u8[2]);
            else if (batt.u8[0] <= 100) socPct = static_cast<int16_t>(batt.u8[0]);
        }
        const uint8_t motorRaw  = vi3.u8[3];
        int16_t motorTemp = (motorRaw == 0xFFu) ? 0 : static_cast<int16_t>(motorRaw) - 40;

        uint16_t rawVolt10 = 0, rawCurr10 = 0, rawBattTemp = 0;
        memcpy(&rawVolt10,    &vi3.u8[11], 2);
        memcpy(&rawCurr10,    &vi3.u8[13], 2);
        memcpy(&rawBattTemp,  &vi3.u8[9],  2);
        const float rawVoltV = (rawVolt10 != 0u && rawVolt10 != 0xFFFFu)
                             ? static_cast<float>(rawVolt10) * 0.1f : 0.0f;
        const float packVoltV = rawVoltV * cal_.volt_scale;
        float packTempC = (rawBattTemp == 0xFFFFu)
                        ? 0.0f : (static_cast<float>(rawBattTemp) - 400.0f) * 0.1f;
        bool currEst = false;
        float packCurrA = 0.0f;
        if (isAe7_) {
            packCurrA = hk_ae7_decode_current_a(
                rawCurr10, powerW, packVoltV, isCharging, cal_.curr_mode, &currEst);
            if (isCharging && powerW == 0.0f && fabsf(packCurrA) >= 0.2f) {
                powerW = packVoltV * packCurrA;
            }
        } else {
            float rawCurrA = 0.0f;
            if (rawCurr10 != 0u && rawCurr10 != 0xFFFFu) {
                rawCurrA = static_cast<float>(rawCurr10) * 0.1f - 1000.0f;
            }
            packCurrA = hk_ecu_cal_compute_current_a(&cal_, rawCurrA, powerW, packVoltV, &currEst);
            if (suppressCharge) {
                // While riding/ready, ignore the unsigned vi3 meter amplitude and
                // derive bus current strictly from controller power / voltage.
                packCurrA = packVoltV > 20.0f ? powerW / packVoltV : 0.0f;
                currEst = (fabsf(powerW) > 15.0f);
            } else if (isCharging && fabsf(rawCurrA) >= 0.2f) {
                packCurrA = -fabsf(rawCurrA);
                currEst = false;
                if (powerW == 0.0f) powerW = packVoltV * packCurrA;
            }
        }

        // Temperature sentinel filter (valid_mask bit0..2) + raw_tire decode (bit3..4)
        // NOTE: On AE5i SW.1.01.15 (libmcucommodule.so:0x36ec6), vi1[5..6] is a legacy
        // ICE coolant-temp field (raw - 48) — NOT controller temperature. Passing 25
        // yields a bogus -23 C. Only mark ctrl_temp valid on AE7 (or via Purser BLE).
        uint32_t validMask = 0;
        if (motorRaw != 0xFFu && motorTemp > -38 && motorTemp < 215) validMask |= 1u;
        if (isAe7_ && vi1.i32[5] == 0 && ctrlTempC > -38 && ctrlTempC < 215) validMask |= 2u;
        if (rawBattTemp != 0xFFFFu && packTempC > -38 && packTempC < 215) validMask |= 4u;
        if (isAe7_ && (vi2.u8[23] & 0x80u) != 0u) {
            const uint8_t ae7MotRaw = vi2.u8[21];
            if (ae7MotRaw != 0u && ae7MotRaw != 0xFFu) {
                const int16_t mt = static_cast<int16_t>(ae7MotRaw) - 40;
                if (mt > -38 && mt < 215) {
                    motorTemp = mt;
                    validMask |= 1u;
                }
            }
            const uint8_t ae7TMaxRaw = vi2.u8[19];
            if (!(validMask & 4u) && ae7TMaxRaw != 0u && ae7TMaxRaw != 0xFFu) {
                const float pt = static_cast<float>(static_cast<int>(ae7TMaxRaw) - 40);
                if (pt > -38.0f && pt < 150.0f) {
                    packTempC = pt;
                    validMask |= 4u;
                }
            }
        }
        const HkTireDecoded mcuTire = hk_tire_decode_mcu_raw(tire.u32);
        uint16_t frontKpa = mcuTire.front_kpa;
        uint16_t rearKpa  = mcuTire.rear_kpa;
        int16_t frontC    = mcuTire.front_c;
        int16_t rearC     = mcuTire.rear_c;
        validMask |= mcuTire.valid_bits;
        if (isAe7_ && (validMask & 24u) == 0u) {
            if (!ae7TirePolledOnce_ || (tickCount_ % 10u) == 0u) {
                pollAe7BleTire();
                ae7TirePolledOnce_ = true;
            }
            uint32_t bleRaw[10] = {};
            const HkTireDecoded bleTire = hk_ae7_decode_ble_tire(&ae7BleTire_, bleRaw);
            frontKpa = bleTire.front_kpa;
            rearKpa  = bleTire.rear_kpa;
            frontC   = bleTire.front_c;
            rearC    = bleTire.rear_c;
            validMask |= bleTire.valid_bits;
            bool nativeTireZero = true;
            for (int i = 0; i < 40; ++i) {
                if (tire.u8[i] != 0u) { nativeTireZero = false; break; }
            }
            if (nativeTireZero) {
                memcpy(tire.u32, bleRaw, 40u);
            }
        }

        uint32_t imuOnline = 0, imuCalibrated = 0;
        int32_t imuRaw[6] = {0, 0, 0, 0, 0, 0};
        float imuRoll = 0.0f, imuPitch = 0.0f, imuLon = 0.0f, imuLat = 0.0f, imuMaxLean = 0.0f;
        copyImuSnapshot(imuOnline, imuCalibrated, imuRaw, imuRoll, imuPitch,
                        imuLon, imuLat, imuMaxLean);
        if (imuOnline) validMask |= 32u;
        if (imuOnline && imuCalibrated) validMask |= 64u;

        uint32_t flags = HK_VFLAG_VALID;
        if (isAe7_)     flags |= HK_VFLAG_PLATFORM_AE7;
        if (pwrOn != 0) flags |= HK_VFLAG_KL15_ON;
        if (isReady)    flags |= HK_VFLAG_READY;
        if (cfride)     flags |= HK_VFLAG_RIDING;
        if (isAe7_) {
            // AE7 indicator_lamp layout verified in libmcucommodule.so
            // mcucom_rx_indicator_lamp_handle @0x48201:
            //   lamp[1]=ABS_fault enum (0/1 off/normal, >=2 active fault)
            //   lamp[3]=TC enum (0/1 valid; parked frame sends 5 = no-op)
            //   lamp[5] bits[7:6]=CruiseControl (only value 1 = CCS light on)
            const uint8_t lampB1 = reinterpret_cast<const uint8_t *>(lamp.u32)[1];
            const uint8_t lampB3 = reinterpret_cast<const uint8_t *>(lamp.u32)[3];
            if (lampB3 == 1u) flags |= HK_VFLAG_TCS_ACTIVE;
            if (lampB1 > 1u)  flags |= HK_VFLAG_ABS_FAULT;
            if (((lampB5 >> 6) & 0x03u) == 1u) flags |= HK_VFLAG_CRUISE;
        } else {
            if (reinterpret_cast<const uint8_t *>(lamp.u32)[3]) flags |= HK_VFLAG_TCS_ACTIVE;
            if (reinterpret_cast<const uint8_t *>(lamp.u32)[1]) flags |= HK_VFLAG_ABS_FAULT;
            // Only lamp[5] bits[7:6] == 1 means active cruise control (accStat is ignition ACC key-on!).
            if (((lampB5 >> 6) & 0x03u) == 1u) flags |= HK_VFLAG_CRUISE;
        }
        if (isHold)     flags |= HK_VFLAG_AUTO_HOLD;
        if (lampB4 & 0x30u) flags |= HK_VFLAG_SIDE_STAND;
        if (isCharging) flags |= HK_VFLAG_CHARGING;
        if (powerW < -10.0f && !isCharging) flags |= HK_VFLAG_REGEN_ACTIVE;
        if (currEst)    flags |= HK_VFLAG_CURR_ESTIMATED;
        flags |= HK_VFLAG_ECU_CAL_APPLIED | HK_VFLAG_TEMP_VALID_MASK |
                 HK_VFLAG_CHARGE_GUARD_V2;
        if (validMask & 24u) flags |= HK_VFLAG_TIRE_VALID;
        if (imuOnline) flags |= HK_VFLAG_IMU_ONLINE;
        if (imuCalibrated) flags |= HK_VFLAG_IMU_CALIBRATED;

        // --- Continuous session integration (charging never pollutes positive energy/peaks) ---
        if (dtSec > 0.0) {
            if (speedKmh > 0.1f) {
                tripDistKm_ += static_cast<double>(speedKmh) * (dtSec / 3600.0);
                movingSec_  += dtSec;
            }
            if (powerW > 0.0f && !isCharging) {
                tripEnergyWh_ += static_cast<double>(powerW) * (dtSec / 3600.0);
            } else if (powerW < 0.0f && !isCharging) {
                regenEnergyWh_ += static_cast<double>(-powerW) * (dtSec / 3600.0);
            }
        }
        if (speedKmh > maxSpeedKmh_) maxSpeedKmh_ = speedKmh;
        const float powerKw = powerW * 0.001f;
        if (!isCharging && powerKw > maxPowerKw_) maxPowerKw_ = powerKw;
        if (!isCharging && packCurrA > maxBusCurrA_) maxBusCurrA_ = packCurrA;

        const uint32_t guardHits = hk_guard::suppressedHits();
        if (guardHits != lastLoggedGuardHits_) {
            lastLoggedGuardHits_ = guardHits;
            if (guardHits > 0u) {
                std::fprintf(stderr, "[HK-GUARD] hits=%u\n", guardHits);
                std::fflush(stderr);
            }
        }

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
        shm_->throttle_raw    = 0;
        shm_->motor_temp_c    = (validMask & 1u) ? motorTemp : 0;
        shm_->ctrl_temp_c     = (validMask & 2u) ? ctrlTempC : 0;

        shm_->pack_voltage_v  = packVoltV;
        shm_->pack_current_a  = packCurrA;
        shm_->pack_temp_c     = (validMask & 4u) ? static_cast<int16_t>(lrintf(packTempC)) : 0;
        shm_->front_tire_kpa  = frontKpa;
        shm_->front_tire_c    = frontC;
        shm_->rear_tire_kpa   = rearKpa;
        shm_->rear_tire_c     = rearC;
        shm_->soc_pct         = socPct;
        shm_->est_range_km    = static_cast<float>(rangeRaw);
        shm_->odo_km          = static_cast<float>(tripTot.i32[0]) * 0.1f;
        shm_->batt_12v_v      = static_cast<float>(batt12vRaw) * (isAe7_ ? 0.01f : 0.001f);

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

        shm_->valid_mask       = validMask;
        shm_->imu_roll_deg     = imuRoll;
        shm_->imu_pitch_deg    = imuPitch;
        shm_->imu_lon_g        = imuLon;
        shm_->imu_lat_g        = imuLat;
        shm_->imu_max_lean_deg = imuMaxLean;
        memcpy(shm_->imu_raw, imuRaw, sizeof(shm_->imu_raw));
        memcpy(&shm_->pos_angle_raw, &vi3.u8[4], sizeof(shm_->pos_angle_raw));
        shm_->charge_guard_hits = guardHits > 0xFFFFu ? 0xFFFFu : static_cast<uint16_t>(guardHits);
        hk_imu::Engine::instance().applyToSnapshot(shm_);

        memcpy(shm_->raw_vi1,      vi1.i32,     sizeof(shm_->raw_vi1));
        memcpy(shm_->raw_vi2,      vi2.u8,      sizeof(shm_->raw_vi2));
        memcpy(shm_->raw_vi3,      vi3.u8,      sizeof(shm_->raw_vi3));
        memcpy(shm_->raw_lamp,     lamp.u32,    sizeof(shm_->raw_lamp));
        memcpy(shm_->raw_batt,     batt.u8,     sizeof(shm_->raw_batt));
        memcpy(shm_->raw_trip_tot, tripTot.i32, sizeof(shm_->raw_trip_tot));
        memcpy(shm_->raw_trip1,    trip1.i32,   sizeof(shm_->raw_trip1));
        memcpy(shm_->raw_trip2,    trip2.i32,   sizeof(shm_->raw_trip2));
        memcpy(shm_->raw_tire,     tire.u8,     sizeof(shm_->raw_tire));
        memcpy(shm_->raw_sys,      sys.u32,     sizeof(shm_->raw_sys));
        memcpy(shm_->raw_charger,  chg.u8,      sizeof(shm_->raw_charger));
        memcpy(shm_->raw_pilot,    pilot.u8,    sizeof(shm_->raw_pilot));
        shm_->raw_power_on = pwrOn;
        shm_->raw_acc_stat = accStat;
        shm_->raw_cfride   = cfride;
        shm_->reserved[0]  = g_homeToolbarState;
        shm_->reserved[1]  = g_homeInfoGroup;

        __sync_synchronize();
        shm_->seq = nextSeq + 1u;

        if (flushTxtRequested_) {
            flushTxtRequested_ = false;
            queueTxtSnapshot();
        }

        // yaffs2 text snapshot is written by a low-priority background thread, NEVER from
        // this Launcher GUI thread.
        maybePostTextSnapshot(nowMs, speedKmh, powerW, packVoltV, gear, rideMode, socPct, flags, guardHits,
                              frontKpa, rearKpa);
    }

private:
    struct ImuShared {
        volatile uint32_t seq;
        volatile uint32_t online;
        volatile uint32_t calibrated;
        volatile int32_t  raw[6];
        volatile float    roll;
        volatile float    pitch;
        volatile float    lon;
        volatile float    lat;
        volatile float    max_lean;
    };

    static bool hostIsAe7()
    {
        char buf[512];
        const char *paths[] = { "/proc/sys/kernel/hostname", "/init.environ.rc" };
        for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); ++i) {
            const int fd = ::open(paths[i], O_RDONLY | O_CLOEXEC);
            if (fd < 0) continue;
            const ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
            ::close(fd);
            if (n <= 0) continue;
            buf[n] = '\0';
            for (ssize_t k = 0; k < n; ++k) {
                if (buf[k] >= 'a' && buf[k] <= 'z') buf[k] = static_cast<char>(buf[k] - 32);
            }
            if (strstr(buf, "FB70") || strstr(buf, "AE7")) return true;
        }
        return false;
    }

    static void findLeafRecursive(const char *dir, const char *leaf,
                                  char *out, size_t cap, int depth)
    {
        if (!out || cap == 0 || out[0] || depth <= 0) return;
        DIR *d = ::opendir(dir);
        if (!d) return;
        struct dirent *e;
        while ((e = ::readdir(d)) != nullptr) {
            if (e->d_name[0] == '.') continue;
            char p[256];
            std::snprintf(p, sizeof(p), "%s/%s", dir, e->d_name);
            struct stat st;
            if (::stat(p, &st) != 0) continue;
            if (S_ISREG(st.st_mode)) {
                if (std::strcmp(e->d_name, leaf) == 0) {
                    std::snprintf(out, cap, "%s", p);
                    break;
                }
            } else if (S_ISDIR(st.st_mode)) {
                findLeafRecursive(p, leaf, out, cap, depth - 1);
                if (out[0]) break;
            }
        }
        ::closedir(d);
    }

    static void locateImuPaths(char *sensor, size_t scap, char *initPath, size_t icap)
    {
        if (sensor && scap) {
            sensor[0] = '\0';
            const char *cands[] = {
                kImuSysfsSensor,
                "/sys/devices/virtual/misc/qmi8658/sensordata",
                "/sys/class/misc/qmi8658/qmi8610/sensordata"
            };
            for (size_t i = 0; i < sizeof(cands) / sizeof(cands[0]); ++i) {
                struct stat st;
                if (::stat(cands[i], &st) == 0 && S_ISREG(st.st_mode)) {
                    std::snprintf(sensor, scap, "%s", cands[i]);
                    break;
                }
            }
            if (!sensor[0]) findLeafRecursive("/sys/devices/virtual/misc", "sensordata", sensor, scap, 4);
        }
        if (initPath && icap) {
            initPath[0] = '\0';
            const char *cands[] = {
                kImuSysfsInit,
                "/sys/devices/virtual/misc/qmi8658/init_imu",
                "/sys/class/misc/qmi8658/qmi8610/init_imu"
            };
            for (size_t i = 0; i < sizeof(cands) / sizeof(cands[0]); ++i) {
                struct stat st;
                if (::stat(cands[i], &st) == 0 && S_ISREG(st.st_mode)) {
                    std::snprintf(initPath, icap, "%s", cands[i]);
                    break;
                }
            }
            if (!initPath[0]) findLeafRecursive("/sys/devices/virtual/misc", "init_imu", initPath, icap, 4);
        }
    }

    static bool readImuRaw(const char *path, int32_t out[6])
    {
        if (!path || !path[0] || !out) return false;
        const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) return false;
        char buf[160];
        const ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
        ::close(fd);
        if (n <= 0) return false;
        buf[n] = '\0';
        int v[6] = {0, 0, 0, 0, 0, 0};
        if (std::sscanf(buf, "%d %d %d %d %d %d", &v[0], &v[1], &v[2],
                        &v[3], &v[4], &v[5]) != 6) return false;
        for (int i = 0; i < 6; ++i) out[i] = static_cast<int32_t>(v[i]);
        return true;
    }

    static void sleepMs(long ms)
    {
        struct timespec ts;
        ts.tv_sec = ms / 1000;
        ts.tv_nsec = (ms % 1000) * 1000000L;
        ::nanosleep(&ts, nullptr);
    }

    static void rodriguesAlignToZ(const double u[3], float R[9])
    {
        const double s = std::sqrt(u[0] * u[0] + u[1] * u[1]);
        if (s < 1e-6) {
            if (u[2] >= 0.0) {
                R[0]=1; R[1]=0; R[2]=0; R[3]=0; R[4]=1; R[5]=0; R[6]=0; R[7]=0; R[8]=1;
            } else {
                R[0]=1; R[1]=0; R[2]=0; R[3]=0; R[4]=-1; R[5]=0; R[6]=0; R[7]=0; R[8]=-1;
            }
            return;
        }
        const double kx = u[1] / s, ky = -u[0] / s, kz = 0.0;
        const double K[3][3] = {
            { 0.0, -kz,  ky },
            { kz, 0.0, -kx },
            {-ky,  kx, 0.0 }
        };
        const double c = u[2] > 1.0 ? 1.0 : (u[2] < -1.0 ? -1.0 : u[2]);
        const double fac = (1.0 - c) / (s * s);
        for (int i = 0; i < 3; ++i) {
            for (int j = 0; j < 3; ++j) {
                double k2 = 0.0;
                for (int l = 0; l < 3; ++l) k2 += K[i][l] * K[l][j];
                const double v = (i == j ? 1.0 : 0.0) + K[i][j] + k2 * fac;
                R[i * 3 + j] = static_cast<float>(v);
            }
        }
    }

    void publishImu(bool online, bool calibrated, const int32_t raw[6],
                    float roll, float pitch, float lon, float lat, float maxLean)
    {
        const uint32_t s0 = imuShared_.seq;
        imuShared_.seq = (s0 + 1u) | 1u;
        __sync_synchronize();
        imuShared_.online = online ? 1u : 0u;
        imuShared_.calibrated = calibrated ? 1u : 0u;
        for (int i = 0; i < 6; ++i) imuShared_.raw[i] = raw ? raw[i] : 0;
        imuShared_.roll = roll;
        imuShared_.pitch = pitch;
        imuShared_.lon = lon;
        imuShared_.lat = lat;
        imuShared_.max_lean = maxLean;
        __sync_synchronize();
        imuShared_.seq = (s0 + 2u) & ~1u;
    }

    void copyImuSnapshot(uint32_t &online, uint32_t &calibrated, int32_t raw[6],
                         float &roll, float &pitch, float &lon, float &lat, float &maxLean)
    {
        for (int attempt = 0; attempt < 4; ++attempt) {
            const uint32_t s1 = imuShared_.seq;
            if (s1 == 0u) return;
            if (s1 & 1u) continue;
            __sync_synchronize();
            online = imuShared_.online;
            calibrated = imuShared_.calibrated;
            for (int i = 0; i < 6; ++i) raw[i] = imuShared_.raw[i];
            roll = imuShared_.roll;
            pitch = imuShared_.pitch;
            lon = imuShared_.lon;
            lat = imuShared_.lat;
            maxLean = imuShared_.max_lean;
            __sync_synchronize();
            if (imuShared_.seq == s1) return;
        }
    }

    static void *imuMain(void *arg)
    {
        Collector *self = static_cast<Collector *>(arg);
        sigset_t mask;
        sigfillset(&mask);
        pthread_sigmask(SIG_BLOCK, &mask, nullptr);
        ::setpriority(PRIO_PROCESS, 0, 10);
        self->imuLoop();
        return nullptr;
    }

    void imuLoop()
    {
        char sensorPath[256] = {0};
        char initPath[256] = {0};
        locateImuPaths(sensorPath, sizeof(sensorPath), initPath, sizeof(initPath));
        if (initPath[0]) {
            const int fd = ::open(initPath, O_RDONLY | O_CLOEXEC);
            if (fd >= 0) {
                char tmp[256];
                const ssize_t n = ::read(fd, tmp, sizeof(tmp));
                (void)n;
                ::close(fd);
            }
        }
        HkImuCalConfig cal;
        hk_imu_cal_load_nand(&cal);
        uint32_t lastReq = cal.calibrate_req_seq;
        bool calibrated = cal.calibrated != 0u;
        float roll = 0.0f, pitch = 0.0f, lon = 0.0f, lat = 0.0f, maxLean = 0.0f;
        float fx = 0.0f, fy = 0.0f, fz = 1.0f;
        bool haveFilter = false;
        uint32_t pathRetry = 0;
        bool loggedOffline = false;
        bool loggedCal = false;

        while (!imuStop_) {
            if (!sensorPath[0] && (++pathRetry % 100u) == 0u) {
                locateImuPaths(sensorPath, sizeof(sensorPath), initPath, sizeof(initPath));
                if (initPath[0]) {
                    const int fd = ::open(initPath, O_RDONLY | O_CLOEXEC);
                    if (fd >= 0) {
                        char tmp[64];
                        const ssize_t n = ::read(fd, tmp, sizeof(tmp));
                        (void)n;
                        ::close(fd);
                    }
                }
            }

            HkImuCalConfig shmCal;
            if (hk_imu_cal_load_shm(&shmCal)) {
                cal = shmCal;
                calibrated = cal.calibrated != 0u;
            }

            if (cal.calibrate_req_seq != lastReq) {
                lastReq = cal.calibrate_req_seq;
                double sum[6] = {0, 0, 0, 0, 0, 0};
                int32_t lastRaw[6] = {0, 0, 0, 0, 0, 0};
                int count = 0;
                for (int frame = 0; frame < 30 && !imuStop_; ++frame) {
                    int32_t raw[6];
                    if (sensorPath[0] && readImuRaw(sensorPath, raw)) {
                        bool allZero = true;
                        for (int k = 0; k < 6; ++k) {
                            if (raw[k] != 0) { allZero = false; break; }
                        }
                        if (!allZero) {
                            for (int k = 0; k < 6; ++k) sum[k] += raw[k];
                            for (int k = 0; k < 6; ++k) lastRaw[k] = raw[k];
                            ++count;
                        }
                    }
                    if (frame != 29) sleepMs(48); // ~20 Hz, complete inside 1.5 s window
                }
                if (count > 0) {
                    double mean[6];
                    for (int k = 0; k < 6; ++k) mean[k] = sum[k] / count;
                    const double G0 = std::sqrt(mean[0] * mean[0] + mean[1] * mean[1] +
                                                mean[2] * mean[2]);
                    if (G0 >= 10.0) {
                        double u[3] = {mean[0] / G0, mean[1] / G0, mean[2] / G0};
                        float R[9];
                        rodriguesAlignToZ(u, R);
                        cal.magic = HK_IMUCAL_MAGIC;
                        cal.calibrated = 1u;
                        cal.calibrate_req_seq = lastReq;
                        cal.acc_norm_1g = static_cast<float>(G0);
                        cal.mount_roll_deg = static_cast<float>(std::atan2(u[1], u[2]) * 180.0 / M_PI);
                        cal.mount_pitch_deg = static_cast<float>(
                            std::atan2(-u[0], std::sqrt(u[1] * u[1] + u[2] * u[2])) * 180.0 / M_PI);
                        for (int k = 0; k < 3; ++k) cal.gyro_bias[k] = static_cast<float>(mean[3 + k]);
                        for (int k = 0; k < 9; ++k) cal.rot[k] = R[k];
                        hk_imu_cal_save_all(&cal);
                        calibrated = true;
                        roll = pitch = lon = lat = 0.0f;
                        maxLean = 0.0f;
                        haveFilter = false;
                        publishImu(true, true, lastRaw, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
                        if (!loggedCal) {
                            loggedCal = true;
                            std::fprintf(stderr, "[HK-IMU] calibrated G0=%.1f pitch=%.2f roll=%.2f\n",
                                         G0, (double)cal.mount_pitch_deg, (double)cal.mount_roll_deg);
                            std::fflush(stderr);
                        }
                    } else {
                        std::fprintf(stderr, "[HK-IMU] calibration rejected G0=%.2f\n", G0);
                        std::fflush(stderr);
                    }
                }
                continue;
            }

            int32_t raw[6] = {0, 0, 0, 0, 0, 0};
            bool ok = sensorPath[0] && readImuRaw(sensorPath, raw);
            bool allZero = true;
            for (int k = 0; k < 6; ++k) {
                if (raw[k] != 0) { allZero = false; break; }
            }
            if (!ok || allZero) {
                if (!loggedOffline && imuRidingFlag_ != 0u) {
                    loggedOffline = true;
                }
                publishImu(false, calibrated, raw, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
                sleepMs(50);
                continue;
            }

            if (!calibrated) {
                publishImu(true, false, raw, 0.0f, 0.0f, 0.0f, 0.0f, maxLean);
                sleepMs(50);
                continue;
            }

            float G = cal.acc_norm_1g;
            if (!(G >= 10.0f)) {
                G = std::sqrt(static_cast<float>(raw[0] * raw[0] + raw[1] * raw[1] + raw[2] * raw[2]));
                if (G < 10.0f) G = 1.0f;
            }
            const float ax = static_cast<float>(raw[0]);
            const float ay = static_cast<float>(raw[1]);
            const float az = static_cast<float>(raw[2]);
            const float gxv = static_cast<float>(raw[3]) - cal.gyro_bias[0];
            const float gyv = static_cast<float>(raw[4]) - cal.gyro_bias[1];
            const float gzv = static_cast<float>(raw[5]) - cal.gyro_bias[2];
            const float R[9] = {
                cal.rot[0], cal.rot[1], cal.rot[2],
                cal.rot[3], cal.rot[4], cal.rot[5],
                cal.rot[6], cal.rot[7], cal.rot[8]
            };
            float bx = (R[0] * ax + R[1] * ay + R[2] * az) / G;
            float by = (R[3] * ax + R[4] * ay + R[5] * az) / G;
            float bz = (R[6] * ax + R[7] * ay + R[8] * az) / G;
            const float dt = 0.05f;
            if (!haveFilter) {
                fx = bx; fy = by; fz = bz;
                haveFilter = true;
            } else {
                const float alpha = std::min(1.0f, dt * 5.0f);
                fx += (bx - fx) * alpha;
                fy += (by - fy) * alpha;
                fz += (bz - fz) * alpha;
            }
            lon = fx;
            lat = fy;
            const float denom = std::sqrt(fy * fy + fz * fz);
            const float rollAcc = std::atan2(fy, fz) * 180.0f / 3.14159265358979323846f;
            const float pitchAcc = std::atan2(-fx, denom) * 180.0f / 3.14159265358979323846f;

            const float gyroScale = (G >= 200.0f) ? (1.0f / 64.0f) : 57.29578f;
            const float rvx = (R[0] * gxv + R[1] * gyv + R[2] * gzv) * gyroScale;
            const float rvy = (R[3] * gxv + R[4] * gyv + R[5] * gzv) * gyroScale;
            const float speed = imuSpeedKmh_;
            if (speed < 3.0f) {
                const float k = std::min(1.0f, dt * 5.0f);
                roll += (rollAcc - roll) * k;
                pitch += (pitchAcc - pitch) * k;
            } else {
                float gr = rvx > 300.0f ? 300.0f : (rvx < -300.0f ? -300.0f : rvx);
                float gp = rvy > 300.0f ? 300.0f : (rvy < -300.0f ? -300.0f : rvy);
                roll += gr * dt;
                pitch += gp * dt;
                const float k = std::min(1.0f, dt * 1.5f);
                roll += (rollAcc - roll) * k;
                pitch += (pitchAcc - pitch) * k;
            }
            if (roll > 90.0f) roll = 90.0f;
            if (roll < -90.0f) roll = -90.0f;
            if (pitch > 90.0f) pitch = 90.0f;
            if (pitch < -90.0f) pitch = -90.0f;
            if (imuRidingFlag_ != 0u) {
                const float a = std::fabs(roll);
                if (a > maxLean) maxLean = a;
            }
            publishImu(true, true, raw, roll, pitch, lon, lat, maxLean);
            sleepMs(50);
        }
    }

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
        fnTrip2_   = reinterpret_cast<FnSret>(lookupSym("_ZN12MCUCOMModule21mcucom_get_TripInfo_2Ev"));
        fnTire_    = reinterpret_cast<FnSret>(lookupSym("_ZN12MCUCOMModule19mcucom_get_tireInfoEv"));
        fnSys_     = reinterpret_cast<FnSret>(lookupSym("_ZN12MCUCOMModule19mcucom_get_sysStateEv"));
        fnChg_     = reinterpret_cast<FnSret>(lookupSym("_ZN12MCUCOMModule25mcucom_get_NowChargerDataEv"));
        fnPilot_   = reinterpret_cast<FnSret>(lookupSym("_ZN12MCUCOMModule29mcucom_get_pilotlight_and_popEv"));

        fnPwrOn_   = reinterpret_cast<FnScalarInt>(lookupSym("_ZN12MCUCOMModule30mcucom_get_PowerONandOFFStatusEv"));
        fnAccStat_ = reinterpret_cast<FnScalarInt>(lookupSym("_ZN12MCUCOMModule19mcucom_get_ACC_statEv"));
        fnCfRide_  = reinterpret_cast<FnScalarU8>(lookupSym("_ZN12MCUCOMModule17mcucom_get_cfrideEv"));
        fnBatType_ = reinterpret_cast<FnScalarU32>(lookupSym("_ZN12MCUCOMModule22mcucom_get_BatteryTypeEv"));

        if (!isAe7_) {
            fnCfcpInst_     = reinterpret_cast<FnCfcpGetInstance>(lookupSym("_ZN11CfcpControl11getInstanceEv"));
            fnCfcpSetBytes_ = reinterpret_cast<FnCfcpSetBytes>(lookupSym("_ZN11CfcpControl24setBytesVehiclePropValueEiiSt6vectorIhSaIhEE"));
        } else if (!fnPropGet_) {
            resolvePropGet();
        }

        symsReady_ = (mInstancePtr_ != nullptr && fnVi1_ != nullptr && fnBatt_ != nullptr);
    }

    void resetAe7BleTireDefaults()
    {
        ae7BleTire_.front_data     = -1;
        ae7BleTire_.front_temp     = 255;
        ae7BleTire_.rear_data      = -1;
        ae7BleTire_.rear_temp      = 255;
        ae7BleTire_.front_is_learn = 1u;
        ae7BleTire_.front_is_lose  = 0u;
        ae7BleTire_.rear_is_learn  = 1u;
        ae7BleTire_.rear_is_lose   = 0u;
        ae7BleTire_.flags          = 0u;
    }

    void resolvePropGet()
    {
        if (fnPropGet_) return;
        fnPropGet_ = reinterpret_cast<FnPropGet>(::dlsym(RTLD_DEFAULT, "property_get"));
        if (!fnPropGet_) {
            void *h = ::dlopen("libcutils.so", RTLD_LAZY | RTLD_NOLOAD);
            if (h) {
                fnPropGet_ = reinterpret_cast<FnPropGet>(::dlsym(h, "property_get"));
                ::dlclose(h);
            }
        }
    }

    void pollAe7BleTire()
    {
        resetAe7BleTireDefaults();
        if (!fnPropGet_) resolvePropGet();
        if (!fnPropGet_) return;
        ae7BleTire_.flags = 1u; // bit0: property_get resolved

        char buf[64];
        memset(buf, 0, sizeof(buf));
        if (fnPropGet_("persist.sys.front_data", buf, "") > 0) {
            ae7BleTire_.flags |= 2u;
            ae7BleTire_.front_data = hk_ae7_parse_ble_tire_int(buf, -1);
        }
        memset(buf, 0, sizeof(buf));
        if (fnPropGet_("persist.sys.rear_data", buf, "") > 0) {
            ae7BleTire_.flags |= 4u;
            ae7BleTire_.rear_data = hk_ae7_parse_ble_tire_int(buf, -1);
        }
        memset(buf, 0, sizeof(buf));
        fnPropGet_("persist.sys.front_temp", buf, "255");
        ae7BleTire_.front_temp = hk_ae7_parse_ble_tire_int(buf, 255);

        memset(buf, 0, sizeof(buf));
        fnPropGet_("persist.sys.rear_temp", buf, "255");
        ae7BleTire_.rear_temp = hk_ae7_parse_ble_tire_int(buf, 255);

        memset(buf, 0, sizeof(buf));
        fnPropGet_("persist.sys.front_is_learn", buf, "1");
        ae7BleTire_.front_is_learn = (strcmp(buf, "1") == 0) ? 1u : 0u;

        memset(buf, 0, sizeof(buf));
        fnPropGet_("persist.sys.rear_is_learn", buf, "1");
        ae7BleTire_.rear_is_learn = (strcmp(buf, "1") == 0) ? 1u : 0u;

        memset(buf, 0, sizeof(buf));
        fnPropGet_("persist.sys.front_is_lose", buf, "0");
        ae7BleTire_.front_is_lose = (strcmp(buf, "1") == 0) ? 1u : 0u;

        memset(buf, 0, sizeof(buf));
        fnPropGet_("persist.sys.rear_is_lose", buf, "0");
        ae7BleTire_.rear_is_lose = (strcmp(buf, "1") == 0) ? 1u : 0u;
    }

    void sendMcuRawG0(const int16_t g0[3])
    {
        if (isAe7_ || !fnCfcpInst_ || !fnCfcpSetBytes_) return;
        void *inst = fnCfcpInst_();
        if (!inst) return;
        std::vector<uint8_t> payload(8u, 0u);
        memcpy(&payload[0], &g0[0], 2u);
        memcpy(&payload[2], &g0[1], 2u);
        memcpy(&payload[4], &g0[2], 2u);
        payload[6] = 0xA5u;
        payload[7] = static_cast<uint8_t>(
            payload[0] ^ payload[1] ^ payload[2] ^ payload[3] ^ payload[4] ^ payload[5] ^ 0x5Au);
        (void)fnCfcpSetBytes_(inst, 0x21709700, 0, payload);
    }

    void queueTxtSnapshot()
    {
        if (!threadStarted_ || !shm_) return;
        HkVehicleShm local;
        if (!hk_vehicle_read_snapshot(shm_, &local)) {
            if (shm_->seq == 0u) return;
            memcpy(&local, shm_, sizeof(HkVehicleShm));
        }
        pthread_mutex_lock(&mtx_);
        pending_ = local;
        pendingValid_ = true;
        pthread_cond_signal(&cv_);
        pthread_mutex_unlock(&mtx_);
    }

    void maybePostTextSnapshot(uint64_t nowMs, float spd, float pwr, float volt,
                               uint8_t gear, uint8_t ride, int16_t soc, uint32_t flags,
                               uint32_t guardHits, uint16_t frontTireKpa, uint16_t rearTireKpa)
    {
        if (!threadStarted_ || !shm_) return;
        bool post = false;
        if (!firstTxtWritten_) {
            post = true;
        } else if (guardHits != lastGuardHitsTxt_) {
            post = true;
        } else if (nowMs - lastTxtMs_ >= 15000ULL) {
            post = (gear != lastGear_) || (ride != lastRide_) || (soc != lastSoc_) ||
                   (flags != lastFlags_) ||
                   (frontTireKpa != lastFrontTireKpa_) || (rearTireKpa != lastRearTireKpa_) ||
                   fabsf(spd - lastSpd_) >= 0.2f || fabsf(pwr - lastPwr_) >= 15.0f ||
                   fabsf(volt - lastVolt_) >= 0.2f;
        }
        if (!post) return;
        firstTxtWritten_ = true;
        lastTxtMs_ = nowMs;
        lastGear_ = gear; lastRide_ = ride; lastSoc_ = soc; lastFlags_ = flags;
        lastSpd_ = spd; lastPwr_ = pwr; lastVolt_ = volt;
        lastGuardHitsTxt_ = guardHits;
        lastFrontTireKpa_ = frontTireKpa;
        lastRearTireKpa_  = rearTireKpa;
        queueTxtSnapshot();
    }

    static void *writerMain(void *arg)
    {
        Collector *self = static_cast<Collector *>(arg);
        sigset_t mask;
        sigfillset(&mask);
        pthread_sigmask(SIG_BLOCK, &mask, nullptr); // signals only reach Launcher's main thread
        ::setpriority(PRIO_PROCESS, 0, 10);
        // Load persisted switches and ECU calibration once from NAND on this
        // low-priority worker, never from Launcher's GUI thread.
        HkGuardConfig initGuard;
        hk_guard_load_nand(&initGuard);
        HkEcuCalConfig initCal;
        memset(&initCal, 0, sizeof(initCal));
        hk_ecu_cal_load_nand(&initCal, HK_CAL_STOCK_1X);
        self->calNandReady_ = true;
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
    pthread_t imuThread_;
    pthread_mutex_t mtx_;
    pthread_cond_t cv_;
    bool threadStarted_ = false;
    bool imuStarted_ = false;
    volatile sig_atomic_t imuStop_ = 0;
    bool stop_ = false;
    bool pendingValid_ = false;
    HkVehicleShm pending_;
    bool firstTxtWritten_ = false;
    uint64_t lastTxtMs_ = 0;
    uint8_t lastGear_ = 0, lastRide_ = 0;
    int16_t lastSoc_ = 0;
    uint32_t lastFlags_ = 0;
    uint32_t lastGuardHitsTxt_ = 0;
    uint16_t lastFrontTireKpa_ = 0, lastRearTireKpa_ = 0;
    float lastSpd_ = 0.f, lastPwr_ = 0.f, lastVolt_ = 0.f;

    HkVehicleShm *shm_ = nullptr;
    void *dlHandle_ = nullptr;
    void **mInstancePtr_ = nullptr;
    bool symsReady_ = false;
    uint32_t resolveRetry_ = 0;
    int timerId_ = 0;
    int canTxTimerId_ = 0;

    FnSret fnVi1_ = nullptr, fnVi2_ = nullptr, fnVi3_ = nullptr;
    FnSret fnLamp_ = nullptr, fnBatt_ = nullptr, fnTripTot_ = nullptr;
    FnSret fnTrip1_ = nullptr, fnTrip2_ = nullptr, fnTire_ = nullptr, fnSys_ = nullptr;
    FnSret fnChg_ = nullptr, fnPilot_ = nullptr;
    FnScalarInt fnPwrOn_ = nullptr, fnAccStat_ = nullptr;
    FnScalarU8  fnCfRide_ = nullptr;
    FnScalarU32 fnBatType_ = nullptr;
    FnCfcpGetInstance fnCfcpInst_ = nullptr;
    FnCfcpSetBytes    fnCfcpSetBytes_ = nullptr;
    FnPropGet         fnPropGet_ = nullptr;
    HkAe7BleTireRaw   ae7BleTire_{};
    bool ae7TirePolledOnce_ = false;
    bool imuCalLoaded_ = false;
    bool vi2SeenOnline_ = false;
    bool mcuG0ColdSent_ = false;
    uint32_t lastImuCalSeq_ = 0;

    HkEcuCalConfig cal_;
    bool isAe7_ = false;
    volatile bool calNandReady_ = false;
    HkGuardConfig guard_;
    bool guardLoaded_ = false;
    uint32_t lastFlushSeq_ = 0;
    bool flushTxtRequested_ = false;
    uint32_t lastResetTripSeq_ = 0;
    uint32_t tickCount_ = 0;
    uint64_t lastSampleMs_ = 0;
    uint64_t lastRidingMs_ = 0;
    uint32_t sampleCount_ = 0;
    uint32_t lastLoggedGuardHits_ = 0;
    float  maxSpeedKmh_ = 0.0f;
    float  maxPowerKw_  = 0.0f;
    float  maxBusCurrA_ = 0.0f;
    double tripDistKm_   = 0.0;
    double tripEnergyWh_ = 0.0;
    double regenEnergyWh_= 0.0;
    double movingSec_    = 0.0;

    ImuShared imuShared_;
    volatile float imuSpeedKmh_ = 0.0f;
    volatile uint32_t imuRidingFlag_ = 0u;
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
