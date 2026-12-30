#ifndef HK_BRIDGE_SHM_H
#define HK_BRIDGE_SHM_H

#include <stddef.h>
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

#define HK_THEME_FB_PATH     "/tmp/hk-theme.fb"
#define HK_THEME_DIRTY_PATH  "/tmp/hk-theme.dirty"
#define HK_THEME_PID_PATH    "/tmp/hk-theme.pid"
#define HK_THEME_CFG_PATH    "/media/flash/userdata/harukaze/theme.cfg"
#define HK_THEME_MAGIC       0x4D485448u /* 'HTHM' */
#define HK_THEME_HEARTBEAT_STALE_MS 500ULL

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

enum HkThemeFlags {
    HK_TFLAG_ACTIVE           = 1u << 0, /* non-stock theme active */
    HK_TFLAG_READY            = 1u << 1, /* first /tmp/hk-theme.fb published atomically */
    HK_TFLAG_FPS60            = 1u << 2, /* 16 ms overlay polling opt-in */
    HK_TFLAG_OPAQUE_FAST_BLIT = 1u << 3, /* zero-copy RGB32 opaque blit */
    HK_TFLAG_SUSPENDED        = 1u << 4, /* theme engine sleeping off-Home */
    HK_TFLAG_CUSTOM_TAB_BAR   = 1u << 5, /* theme renders its own relocated Home tab preview */
    HK_TFLAG_FULLSCREEN_600   = 1u << 6, /* 1024x600 full-screen QGraphicsScene canvas */
    HK_TFLAG_KEEP_ON_TABS     = 1u << 7, /* stay active while Up/Down browses Home tab rail */
    HK_TFLAG_DOUBLE_BUF       = 1u << 8, /* 2-slot ping-pong /tmp/hk-theme.fb via theme_fb_active_slot */
    HK_TFLAG_HAS_CHARGING     = 1u << 9  /* active theme renders its own charging view/animation */
};

/* Layer 2 (native DashTheme01 status items lifted above Layer 1 theme canvas).
 * Safety warnings (turns/beams/ABS/TCS/fault/tire/side-stand/BT/WiFi/sound) are
 * ALWAYS forced to Layer 2 and have no opt-out bit. */
enum HkStatusLayerBits {
    HK_SLAYER_BATTERY = 1u << 0,
    HK_SLAYER_WEATHER = 1u << 1,
    HK_SLAYER_CLOCK   = 1u << 2,
    HK_SLAYER_GEAR    = 1u << 3,
    HK_SLAYER_MODE    = 1u << 4,
    HK_SLAYER_READY   = 1u << 5,
    HK_SLAYER_CRUISE  = 1u << 6,
    HK_SLAYER_RADAR   = 1u << 7
};

#define HK_SLAYER_DEFAULT_MASK (HK_SLAYER_BATTERY | HK_SLAYER_WEATHER | \
                                HK_SLAYER_CLOCK   | HK_SLAYER_MODE    | \
                                HK_SLAYER_READY   | HK_SLAYER_CRUISE)

#define HK_HOME_CTX_SHM_PATH "/tmp/hk-home-ctx.shm"
#define HK_HOME_CTX_MAGIC    0x58544348u /* 'HCTX' */
#define HK_HOME_CTX_VERSION  1u

typedef struct HkHomeCtxShm {
    uint32_t magic;                /* +0   HK_HOME_CTX_MAGIC */
    uint32_t version;              /* +4   HK_HOME_CTX_VERSION */
    volatile uint32_t seq;         /* +8   Seqlock (odd=writing, even=stable) */
    uint8_t  toolbar_state;        /* +12  DashTheme01::getCurrentToolbar() */
    uint8_t  info_group;           /* +13  0=trip/odo, 1=today, 2=tire */
    uint8_t  music_playing;        /* +14  1 when tb==10 or active playback */
    uint8_t  phone_connected;      /* +15  1 when BT phone icon visible */
    uint8_t  cast_connected;       /* +16  1 when cast/nav active */
    uint8_t  reserved[7];          /* +17..23 ([0]=ChargeWidget, [1]=lang_en, [2]=tire_unit(1=bar,2=kPa,3=psi), [3]=temp_f) */
    uint64_t mono_ms;              /* +24  8B aligned CLOCK_MONOTONIC ms */
    char     music_title[96];      /* +32 */
    char     music_artist[64];     /* +128 */
    char     today_trip_str[24];   /* +192 */
    char     today_energy_str[24]; /* +216 */
    char     today_avg_str[24];    /* +240 */
    char     today_time_str[24];   /* +264 */
    char     trip1_str[24];        /* +288 */
    char     odo_str[24];          /* +312 */
    uint32_t music_cur_s;          /* +336  current playback seconds (from Api_BtPhone::m_signal_playingTime) */
    uint32_t music_tot_s;          /* +340  total track seconds */
    uint8_t  music_has_time;       /* +344  1 when music_tot_s > 0 */
    char     cruise_str[15];       /* +345..359  target cruise speed text scraped from BKT_CRUISE */
    uint8_t  pad[152];             /* +360..511 */
} HkHomeCtxShm;

#ifdef __cplusplus
static_assert(sizeof(HkHomeCtxShm) == 512, "HkHomeCtxShm size must be 512 bytes");
static_assert((offsetof(HkHomeCtxShm, mono_ms) % 8) == 0, "HkHomeCtxShm mono_ms 8B align");
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(HkHomeCtxShm) == 512, "HkHomeCtxShm size must be 512 bytes");
_Static_assert((offsetof(HkHomeCtxShm, mono_ms) % 8) == 0, "HkHomeCtxShm mono_ms 8B align");
#endif

/* 248-byte ABI-compatible lock-free shared control block:
 * - [0..135]   owned by hk-shell under state_seq
 * - [136..247] owned by hkd/hk-theme under theme_state_seq (theme_heartbeat_ms @144, 8B aligned)
 * Neither writer overwrites the other's sub-block. */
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
    /* System-Wide Theme control sub-block (occupies legacy reserved2[112], offset 136..247) */
    uint32_t theme_magic;               /* +136: HK_THEME_MAGIC ('HTHM') */
    volatile uint32_t theme_state_seq;  /* +140: Seqlock for theme sub-block */
    volatile uint64_t theme_heartbeat_ms; /* +144: 8-byte aligned CLOCK_MONOTONIC ms */
    volatile uint32_t theme_fb_write_seq; /* +152: odd while writing /tmp/hk-theme.fb */
    int32_t  theme_pid;                 /* +156: PID of active hk-theme process */
    uint32_t theme_flags;               /* +160: enum HkThemeFlags */
    uint32_t theme_poll_ms;             /* +164: target overlay poll interval (16/33/100) */
    char     active_theme_id[48];       /* +168: active theme id or "stock" */
    /* v0.11.0 full-screen layered theme metadata (occupies theme_reserved[32], offset 216..247) */
    uint32_t theme_status_mask;         /* +216: enum HkStatusLayerBits */
    uint16_t theme_canvas_w;            /* +220: 1024 */
    uint16_t theme_canvas_h;            /* +222: 600 (schema 2) or 456 (schema 1) */
    int16_t  theme_gear_x;              /* +224: >=0 repositions native gear item */
    int16_t  theme_gear_y;              /* +226: >=0 repositions native gear item */
    volatile uint8_t theme_fb_active_slot; /* +228: completed slot (0/1) in double-buffered FB */
    uint8_t  theme_reserved[19];        /* +229..247 */
} HkBridgeShm;

#ifdef __cplusplus
static_assert(sizeof(HkBridgeShm) == 248, "HkBridgeShm ABI size must remain 248 bytes");
static_assert(offsetof(HkBridgeShm, theme_magic) == 136, "theme sub-block must start at 136");
static_assert((offsetof(HkBridgeShm, theme_heartbeat_ms) % 8) == 0, "ARMv7 LDRD/STRD 8-byte alignment");
static_assert(offsetof(HkBridgeShm, theme_status_mask) == 216, "theme_status_mask at 216");
static_assert(offsetof(HkBridgeShm, theme_fb_active_slot) == 228, "theme_fb_active_slot at 228");
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(HkBridgeShm) == 248, "HkBridgeShm ABI size must remain 248 bytes");
_Static_assert(offsetof(HkBridgeShm, theme_magic) == 136, "theme sub-block must start at 136");
_Static_assert((offsetof(HkBridgeShm, theme_heartbeat_ms) % 8) == 0, "ARMv7 LDRD/STRD 8-byte alignment");
_Static_assert(offsetof(HkBridgeShm, theme_status_mask) == 216, "theme_status_mask at 216");
_Static_assert(offsetof(HkBridgeShm, theme_fb_active_slot) == 228, "theme_fb_active_slot at 228");
#endif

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