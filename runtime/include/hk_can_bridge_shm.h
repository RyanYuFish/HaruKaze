#ifndef HK_CAN_BRIDGE_SHM_H
#define HK_CAN_BRIDGE_SHM_H

/* HaruKaze v0.9.4 — AE7-only lock-free CAN1 (0x721 -> 0x7A1) UDS bridge SHM.
 * Completely separate from HkVehicleShm (/tmp/hk-vehicle.shm) so existing
 * vehicle SHM ABI and AE5i platforms remain 100% untouched.
 */

#include <stdint.h>
#include <string.h>

#define HK_CAN_BRIDGE_SHM_PATH "/tmp/hk-can-bridge.shm"
#define HK_CAN_BRIDGE_MAGIC    0x42434b48u /* 'HKCB' */
#define HK_CAN_BRIDGE_VER      1u
#define HK_CAN_BRIDGE_RING_CAP 16u         /* must be power of 2 */
#define HK_CAN_BRIDGE_RING_MSK (HK_CAN_BRIDGE_RING_CAP - 1u)

#define HK_CAN_BRIDGE_TX_ID    0x721u      /* FB70 UDS physical request */
#define HK_CAN_BRIDGE_RX_ID    0x7A1u      /* FB70 UDS physical response */

enum HkCanBridgeFlags : uint32_t {
    HK_CBF_READY      = 1u << 0,
    HK_CBF_AE7        = 1u << 1,
    HK_CBF_HOOK_RX_OK = 1u << 2,
    HK_CBF_CFCP_TX_OK = 1u << 3
};

struct HkCanFrame {
    uint32_t can_id;
    uint8_t  dlc;
    uint8_t  seq;      /* GD32 uplink monotonic sequence byte */
    uint8_t  pad[2];
    uint8_t  data[8];
    uint64_t mono_ms;
};

struct HkCanBridgeShm {
    uint32_t magic;
    uint32_t version;
    volatile uint32_t flags;
    volatile uint32_t tx_head;     /* producer: HatsuKaze */
    volatile uint32_t tx_tail;     /* consumer: libharukaze.so */
    volatile uint32_t rx_head;     /* producer: libharukaze.so */
    volatile uint32_t rx_tail;     /* consumer: HatsuKaze */
    volatile uint32_t tx_sent;
    volatile uint32_t rx_recv;
    volatile uint32_t rx_dup_drop;
    volatile uint32_t tx_err;
    volatile uint32_t last_rx_seq; /* 0xFFFFFFFFu = none yet */
    HkCanFrame tx_ring[HK_CAN_BRIDGE_RING_CAP];
    HkCanFrame rx_ring[HK_CAN_BRIDGE_RING_CAP];
};

static inline void hk_can_bridge_init_struct(HkCanBridgeShm *shm)
{
    if (!shm) return;
    memset(shm, 0, sizeof(*shm));
    shm->magic = HK_CAN_BRIDGE_MAGIC;
    shm->version = HK_CAN_BRIDGE_VER;
    shm->last_rx_seq = 0xFFFFFFFFu;
    __sync_synchronize();
}

static inline bool hk_can_bridge_is_valid(const HkCanBridgeShm *shm)
{
    return shm != nullptr &&
           shm->magic == HK_CAN_BRIDGE_MAGIC &&
           shm->version == HK_CAN_BRIDGE_VER;
}

/* Producer (HatsuKaze) -> Consumer (libharukaze.so). Whitelists CAN ID 0x721 only. */
static inline bool hk_can_bridge_push_tx(HkCanBridgeShm *shm, uint32_t can_id,
                                         const uint8_t *data, uint8_t dlc, uint64_t mono_ms)
{
    if (!hk_can_bridge_is_valid(shm) || !data) return false;
    if (can_id != HK_CAN_BRIDGE_TX_ID || dlc == 0u || dlc > 8u) return false;
    const uint32_t head = shm->tx_head;
    const uint32_t tail = shm->tx_tail;
    __sync_synchronize();
    if ((head - tail) >= HK_CAN_BRIDGE_RING_CAP) return false;
    HkCanFrame &slot = shm->tx_ring[head & HK_CAN_BRIDGE_RING_MSK];
    slot.can_id = can_id;
    slot.dlc = dlc;
    slot.seq = 0u;
    slot.pad[0] = 0u;
    slot.pad[1] = 0u;
    memset(slot.data, 0, sizeof(slot.data));
    memcpy(slot.data, data, dlc);
    slot.mono_ms = mono_ms;
    __sync_synchronize();
    shm->tx_head = head + 1u;
    return true;
}

/* Consumer (libharukaze.so) pops one frame to send over CFCP 0x21709700. */
static inline bool hk_can_bridge_pop_tx(HkCanBridgeShm *shm, HkCanFrame *out)
{
    if (!hk_can_bridge_is_valid(shm) || !out) return false;
    const uint32_t tail = shm->tx_tail;
    const uint32_t head = shm->tx_head;
    __sync_synchronize();
    if (tail == head) return false;
    *out = shm->tx_ring[tail & HK_CAN_BRIDGE_RING_MSK];
    __sync_synchronize();
    shm->tx_tail = tail + 1u;
    return true;
}

/* Producer (libharukaze.so GOT hook on mcucom_rx_setitem6) pushes a 0x7A1 frame.
 * Automatically drops consecutive duplicate GD32 seq frames (CFCP UART retries).
 */
static inline bool hk_can_bridge_push_rx(HkCanBridgeShm *shm, uint8_t seq, uint8_t dlc,
                                         const uint8_t data8[8], uint64_t mono_ms)
{
    if (!hk_can_bridge_is_valid(shm) || !data8) return false;
    if (dlc > 8u) dlc = 8u;
    if (shm->last_rx_seq == static_cast<uint32_t>(seq)) {
        shm->rx_dup_drop = shm->rx_dup_drop + 1u;
        return false;
    }
    shm->last_rx_seq = static_cast<uint32_t>(seq);
    const uint32_t head = shm->rx_head;
    const uint32_t tail = shm->rx_tail;
    __sync_synchronize();
    if ((head - tail) >= HK_CAN_BRIDGE_RING_CAP) {
        return false;
    }
    HkCanFrame &slot = shm->rx_ring[head & HK_CAN_BRIDGE_RING_MSK];
    slot.can_id = HK_CAN_BRIDGE_RX_ID;
    slot.dlc = dlc;
    slot.seq = seq;
    slot.pad[0] = 0u;
    slot.pad[1] = 0u;
    memcpy(slot.data, data8, 8u);
    slot.mono_ms = mono_ms;
    __sync_synchronize();
    shm->rx_head = head + 1u;
    shm->rx_recv = shm->rx_recv + 1u;
    return true;
}

/* Consumer (HatsuKaze) pops one received 0x7A1 frame. */
static inline bool hk_can_bridge_pop_rx(HkCanBridgeShm *shm, HkCanFrame *out)
{
    if (!hk_can_bridge_is_valid(shm) || !out) return false;
    const uint32_t tail = shm->rx_tail;
    const uint32_t head = shm->rx_head;
    __sync_synchronize();
    if (tail == head) return false;
    *out = shm->rx_ring[tail & HK_CAN_BRIDGE_RING_MSK];
    __sync_synchronize();
    shm->rx_tail = tail + 1u;
    return true;
}

static inline void hk_can_bridge_flush_rx(HkCanBridgeShm *shm)
{
    if (!hk_can_bridge_is_valid(shm)) return;
    __sync_synchronize();
    shm->rx_tail = shm->rx_head;
    __sync_synchronize();
}

#endif /* HK_CAN_BRIDGE_SHM_H */
