#ifndef HK_BRIDGE_SHM_H
#define HK_BRIDGE_SHM_H

#include <stdint.h>
#include <time.h>
#include <unistd.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HK_BRIDGE_SHM_PATH   "/tmp/hk-bridge.shm"
#define HK_CTL_FIFO_PATH     "/tmp/hk-ctl.fifo"
#define HK_SHELL_LOCK_PATH   "/tmp/hk-shell.lock"
#define HK_SHELL_PID_PATH    "/tmp/hk-shell.pid"
#define HK_SHELL_IPC_ID      "shell"

#define HK_BRIDGE_MAGIC      0x52424B48u /* 'HKBR' */
#define HK_BRIDGE_VERSION    1u
#define HK_HEARTBEAT_STALE_MS 2500ULL

enum HkInputMode {
    HK_INPUT_OPERATOR = 0, /* Standard U/D/S/L/B/</> single-byte FIFO */
    HK_INPUT_RAWKEY   = 1, /* Press/Release pairs + AE7 Left/Right + 5s Back hold */
    HK_INPUT_ZEELINK  = 2  /* ZeeLink 2s/5s timed hold semantics */
};

enum HkBridgeFlags {
    HK_FLAG_SHELL_READY      = 1u << 0, /* hk-shell has published its first frame */
    HK_FLAG_AT_ROOT          = 1u << 1, /* Short Back should return 0 to exit to cluster */
    HK_FLAG_FPS60            = 1u << 2, /* 16 ms polling opt-in */
    HK_FLAG_OPAQUE_FAST_BLIT = 1u << 3, /* Zero-copy RGB32 1024x456 opaque blit */
    HK_FLAG_VIDEO_APERTURE   = 1u << 4, /* ZeeLink hardware VPP transparent aperture */
    HK_FLAG_NO_LONGBACK_EXIT = 1u << 5  /* Foreground child app: Launcher long-Back must not kill/exit */
};

/* 256-byte lock-free shared control block written by hk-shell, read-only mapped by Launcher.
 * Writers increment state_seq to odd before updating fields, and to even after __sync_synchronize(). */
typedef struct HkBridgeShm {
    uint32_t magic;
    uint32_t version;
    volatile uint32_t state_seq;
    volatile uint32_t fb_write_seq;     /* odd while hk-shell copies a frame into /tmp/hk-shell.fb */
    volatile uint64_t heartbeat_ms;     /* CLOCK_MONOTONIC ms updated by hk-shell */
    int32_t  shell_pid;                 /* PID of active hk-shell process */
    int32_t  active_pid;                /* PID owning current HKFB surface (shell or child app) */
    uint32_t input_mode;                /* enum HkInputMode */
    uint32_t flags;                     /* enum HkBridgeFlags */
    uint32_t poll_interval_ms;          /* Target bridge timer interval (16/33/100/250) */
    uint32_t reserved1[7];
    char     active_ipc_id[64];         /* "shell", "<app_id>", or "zeelink-widget" */
    char     reserved2[112];
} HkBridgeShm;

static inline int hk_max_open_fd(void)
{
    long m = sysconf(_SC_OPEN_MAX);
    if (m < 256) m = 256;
    if (m > 4096) m = 4096;
    return (int)m;
}

/* Close every inherited descriptor >= first (call in a child right before exec). */
static inline void hk_close_fds_from(int first)
{
    const int m = hk_max_open_fd();
    for (int fd = first; fd < m; ++fd) close(fd);
}

static inline uint64_t hk_monotonic_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

#ifdef __cplusplus
}
#endif

#endif /* HK_BRIDGE_SHM_H */