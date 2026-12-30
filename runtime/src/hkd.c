/* hkd — HaruKaze dedicated-port P2P package transport daemon (TCP 10088, HKTP/1)
 *       + lightweight out-of-process supervisor for hk-shell (/tmp/hk-ctl.fifo).
 */
#define _GNU_SOURCE
#include "tweetnacl_ed25519.h"
#include "hk_bridge_shm.h"
#include "hk_theme_engine.hpp"
#include "hk_anim_apply.hpp"

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define HKD_DEFAULT_PORT      10088
#define HKTP_MAGIC            0x48U
#define HKTP_CHAN_DATA        0x00U
#define HKTP_CHAN_CTRL        0x01U
#define HKTP_CHAN_RSP         0x02U
#define HKTP_MAX_FRAME_LEN    65536U

#define CMD_START             0x10000001U
#define CMD_PREPARE           0x10000002U
#define CMD_END               0x10000003U
#define CMD_DATA              0x10000005U
#define CMD_PROGRESS          0x10000006U
#define CMD_RESET             0x10000007U
#define CMD_UNINSTALL         0x10000008U
#define CMD_STATUS            0x10000011U
#define CMD_LOG               0x10000012U
#define CMD_LOGCLEAR          0x10000013U
#define CMD_LAUNCH            0x10000014U
#define CMD_STOP              0x10000015U
#define CMD_HELLO             0x10000020U
#define CMD_AUTH              0x10000021U
#define CMD_FILE_GET          0x10000030U
#define CMD_FILE_PUT_START    0x10000031U
#define CMD_FILE_PUT_END      0x10000032U
#define CMD_FILE_LIST         0x10000033U
#define CMD_FILE_MKDIR        0x10000034U
#define CMD_FILE_DELETE       0x10000035U
#define HKD_LOG_ROTATE_BYTES  (256 * 1024)
#define CMD_HEARTBEAT         0x100000FFU
#define RSP_MASK              0x80000000U

#define HKD_MAX_PKG_SIZE      (8U * 1024U * 1024U)
#define HKD_MAX_FILE_SIZE     (8U * 1024U * 1024U)
#define HKD_MIN_FREE_HEADROOM (8ULL * 1024ULL * 1024ULL)
#define HKD_MAX_REL_PATH      256U

static char g_root[256] = "/media/flash/userdata/harukaze";
static char g_installer_override[256] = "";
static char g_pubkey_file[256] = "/media/flash/nvm/harukaze/authorized_ed25519.pub";
/* Unified default public v1.0 Ed25519 key (NVM authorized_ed25519.pub overrides when present). */
static const uint8_t kOwnerPubKey[32] = {
    0xf3, 0xab, 0xcc, 0x10, 0xd7, 0xfc, 0xdf, 0x41, 0xf2, 0x29, 0xd6, 0x76, 0xd6, 0x07, 0x3c, 0xd3,
    0x3a, 0xfb, 0x1d, 0xfd, 0xfc, 0x09, 0x3a, 0x67, 0x14, 0xa0, 0xdf, 0xce, 0x1c, 0x11, 0x3c, 0xf7
};
static int g_port = HKD_DEFAULT_PORT;
static int g_ctl_fd = -1;
static int g_sfd = -1;
static char **g_argv = NULL;
static pid_t g_shell_pid = -1;
static pid_t g_theme_pid = -1;
static int g_theme_stopping = 0;
static char g_theme_running_id[48] = "stock";
static uint64_t g_theme_crash_ms[3] = { 0, 0, 0 };
static int g_theme_crash_idx = 0;
static uint64_t g_theme_respawn_at_ms = 0;
static uint8_t g_rx_payload[HKTP_MAX_FRAME_LEN + 1];
static uint8_t g_tx_payload[HKTP_MAX_FRAME_LEN];

typedef struct {
    int active;
    int prepared;
    int auto_install;
    int out_fd;
    char filename[128];
    char part_path[352];
    uint64_t expected_size;
    uint64_t received_size;
    uint8_t expected_sha[32];
    hk_sha256_ctx sha_ctx;
} UploadSession;

typedef struct {
    int active;
    int out_fd;
    char rel_path[HKD_MAX_REL_PATH + 1];
    char part_path[640];
    char final_path[640];
    uint64_t expected_size;
    uint64_t received_size;
    uint8_t expected_sha[32];
    hk_sha256_ctx sha_ctx;
} FileSession;

static void hkd_log(const char *fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);

    fprintf(stderr, "[HKD] %s\n", line);
    fflush(stderr);

    int cfd = open("/dev/console", O_WRONLY | O_NOCTTY);
    if (cfd >= 0) {
        char cbuf[540];
        int n = snprintf(cbuf, sizeof(cbuf), "[HKD] %s\n", line);
        if (n > 0) {
            ssize_t wr = write(cfd, cbuf, (size_t)n);
            (void)wr;
        }
        close(cfd);
    }

    char log_path[320];
    snprintf(log_path, sizeof(log_path), "%s/launch.log", g_root);
    struct stat lst;
    if (stat(log_path, &lst) == 0 && lst.st_size > HKD_LOG_ROTATE_BYTES) {
        char old_path[336];
        snprintf(old_path, sizeof(old_path), "%s/launch.log.1", g_root);
        rename(log_path, old_path);
    }
    int lfd = open(log_path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (lfd >= 0) {
        char lbuf[540];
        int n = snprintf(lbuf, sizeof(lbuf), "[HKD] %s\n", line);
        if (n > 0) {
            ssize_t wr = write(lfd, lbuf, (size_t)n);
            (void)wr;
        }
        close(lfd);
    }
}

static void resolve_installer(char *out, size_t cap) {
    if (g_installer_override[0] != '\0') {
        snprintf(out, cap, "%s", g_installer_override);
        return;
    }
    snprintf(out, cap, "%s/bin/hk-install", g_root);
    if (access(out, X_OK) == 0) return;
    snprintf(out, cap, "/application/harukaze/bin/hk-install");
}

static void clear_theme_bridge_shm(void) {
    int fd = open(HK_BRIDGE_SHM_PATH, O_RDWR | O_CLOEXEC);
    if (fd < 0) return;
    struct stat st;
    if (fstat(fd, &st) == 0 && (size_t)st.st_size >= sizeof(HkBridgeShm)) {
        HkBridgeShm *shm = (HkBridgeShm *)mmap(NULL, sizeof(HkBridgeShm),
                                               PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (shm != MAP_FAILED) {
            uint32_t s = (shm->theme_state_seq + 1u) | 1u;
            shm->theme_state_seq = s;
            __sync_synchronize();
            shm->theme_magic = HK_THEME_MAGIC;
            shm->theme_pid = -1;
            shm->theme_flags = 0u;
            shm->theme_heartbeat_ms = 0ULL;
            shm->theme_status_mask = 0u;
            shm->theme_canvas_w = 0u;
            shm->theme_canvas_h = 0u;
            shm->theme_gear_x = -1;
            shm->theme_gear_y = -1;
            shm->theme_fb_active_slot = 0u;
            snprintf(shm->active_theme_id, sizeof(shm->active_theme_id), "stock");
            __sync_synchronize();
            shm->theme_state_seq = s + 1u;
            munmap(shm, sizeof(HkBridgeShm));
        }
    }
    close(fd);
}

static void read_active_theme(char *out, size_t cap) {
    snprintf(out, cap, "stock");
    char p[320];
    snprintf(p, sizeof(p), "%s/theme.cfg", g_root);
    FILE *fp = fopen(p, "rb");
    if (!fp) return;
    char buf[96] = {0};
    size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
    fclose(fp);
    buf[n] = '\0';
    size_t s = 0;
    while (s < n && isspace((unsigned char)buf[s])) ++s;
    size_t e = n;
    while (e > s && isspace((unsigned char)buf[e - 1])) --e;
    if (e > s && (e - s) < cap) {
        size_t len = e - s;
        memcpy(out, buf + s, len);
        out[len] = '\0';
    }
}

static void write_active_theme(const char *id) {
    char tmp[320], dst[320];
    snprintf(tmp, sizeof(tmp), "%s/.th.tmp", g_root);
    snprintf(dst, sizeof(dst), "%s/theme.cfg", g_root);
    FILE *fp = fopen(tmp, "wb");
    if (!fp) return;
    fprintf(fp, "%s\n", (id && id[0]) ? id : "stock");
    fclose(fp);
    rename(tmp, dst);
}

static int resolve_theme_dir(const char *id, char *out, size_t cap) {
    if (!id || !id[0] || strcmp(id, "stock") == 0) return -1;
    char jp[320];
    snprintf(jp, sizeof(jp), "%s/themes.json", g_root);
    FILE *fp = fopen(jp, "rb");
    if (fp) {
        static char buf[8192];
        size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
        fclose(fp);
        buf[n] = '\0';
        char needle[96];
        snprintf(needle, sizeof(needle), "\"id\":\"%s\"", id);
        const char *hit = strstr(buf, needle);
        if (!hit) {
            snprintf(needle, sizeof(needle), "\"id\": \"%s\"", id);
            hit = strstr(buf, needle);
        }
        if (hit) {
            /* QJsonDocument sorts object keys alphabetically ("dir" precedes "id"),
             * so locate the enclosing JSON object {...} around `hit` before searching "dir". */
            const char *obj_start = hit;
            while (obj_start > buf && *obj_start != '{') --obj_start;
            const char *obj_end = strchr(hit, '}');
            const char *dp = strstr(obj_start, "\"dir\"");
            if (dp && (!obj_end || dp < obj_end)) {
                const char *q1 = strchr(dp + 5, '"');
                if (q1 && (!obj_end || q1 < obj_end)) {
                    const char *q2 = strchr(q1 + 1, '"');
                    if (q2 && (!obj_end || q2 < obj_end) && (size_t)(q2 - q1 - 1) < cap) {
                        size_t dlen = (size_t)(q2 - q1 - 1);
                        memcpy(out, q1 + 1, dlen);
                        out[dlen] = '\0';
                        if (access(out, R_OK | X_OK) == 0) return 0;
                    }
                }
            }
        }
    }
    snprintf(out, cap, "%s/themes/%s", g_root, id);
    if (access(out, R_OK | X_OK) == 0) return 0;
    return -1;
}

static void stop_theme_process(void) {
    g_theme_respawn_at_ms = 0;
    if (g_theme_pid > 0) {
        g_theme_stopping = 1;
        kill(g_theme_pid, SIGTERM);
        for (int i = 0; i < 15; ++i) {
            int st = 0;
            pid_t r = waitpid(g_theme_pid, &st, WNOHANG);
            if (r == g_theme_pid || (r < 0 && errno == ECHILD)) { g_theme_pid = -1; break; }
            struct timespec ts = { 0, 20000000L };
            nanosleep(&ts, NULL);
        }
        if (g_theme_pid > 0) {
            kill(g_theme_pid, SIGKILL);
            int st = 0;
            waitpid(g_theme_pid, &st, 0);
            g_theme_pid = -1;
        }
        g_theme_stopping = 0;
    }
    snprintf(g_theme_running_id, sizeof(g_theme_running_id), "stock");
    clear_theme_bridge_shm();
}

static void ensure_theme_running(int wake_sig) {
    char want[48];
    read_active_theme(want, sizeof(want));
    if (strcmp(want, "stock") == 0 || want[0] == '\0') {
        stop_theme_process();
        return;
    }
    if (g_theme_pid > 0 && kill(g_theme_pid, 0) == 0) {
        if (strcmp(g_theme_running_id, want) == 0) {
            if (wake_sig) kill(g_theme_pid, SIGUSR1);
            return;
        }
        stop_theme_process();
    } else {
        g_theme_pid = -1;
    }

    char tdir[384];
    if (resolve_theme_dir(want, tdir, sizeof(tdir)) != 0) {
        hkd_log("theme %s dir missing -> fallback stock", want);
        write_active_theme("stock");
        clear_theme_bridge_shm();
        return;
    }

    char self_bin[320];
    snprintf(self_bin, sizeof(self_bin), "%s/bin/hkd", g_root);
    if (access(self_bin, X_OK) != 0) {
        ssize_t slen = readlink("/proc/self/exe", self_bin, sizeof(self_bin) - 1);
        if (slen <= 0) {
            snprintf(self_bin, sizeof(self_bin), "%s/bin/hkd", g_root);
        } else {
            self_bin[slen] = '\0';
        }
    }

    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        setpriority(PRIO_PROCESS, 0, 2);
        hk_close_fds_from(3);
        setenv("LD_LIBRARY_PATH",
               "/usr/local/lib:/usr/local/qt/lib:/lib:/usr/lib:/application/lib", 1);
        setenv("HARUKAZE_ROOT", g_root, 1);
        char *targv[] = { self_bin, "--theme", tdir, NULL };
        execv(self_bin, targv);
        _exit(127);
    }
    if (pid > 0) {
        g_theme_pid = pid;
        g_theme_stopping = 0;
        snprintf(g_theme_running_id, sizeof(g_theme_running_id), "%s", want);
        hkd_log("spawned hk-theme pid=%d id=%s dir=%s", (int)pid, want, tdir);
    }
}

static void soft_restart_launcher_if_parked(void) {
    /* Tier-2 hot-reload: hard park gate (gear == P && speed < 0.1 km/h) */
    int fd = open("/tmp/hk-vehicle.shm", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd >= 0) {
        struct stat st;
        if (fstat(fd, &st) == 0 && st.st_size >= 64) {
            uint8_t buf[64];
            if (read(fd, buf, sizeof(buf)) == (ssize_t)sizeof(buf)) {
                uint32_t magic = 0;
                memcpy(&magic, buf, 4);
                uint8_t gear = buf[28];
                float spd = 0.0f;
                memcpy(&spd, buf + 32, 4);
                if (magic == 0x48564b48u && (gear != 0 || spd >= 0.1f)) {
                    close(fd);
                    hkd_log("soft-restart refused: gear=%u speed=%.1f (must be P & 0)",
                            (unsigned)gear, (double)spd);
                    return;
                }
            }
        }
        close(fd);
    }

    stop_theme_process();
    if (g_shell_pid > 0) { kill(g_shell_pid, SIGTERM); }

    /* Find exact Launcher PID via /proc/<pid>/comm (never broad pkill) */
    DIR *pd = opendir("/proc");
    if (!pd) return;
    struct dirent *de;
    pid_t target = -1;
    while ((de = readdir(pd)) != NULL) {
        if (!isdigit((unsigned char)de->d_name[0])) continue;
        char cp[64];
        snprintf(cp, sizeof(cp), "/proc/%s/comm", de->d_name);
        FILE *cf = fopen(cp, "rb");
        if (!cf) continue;
        char comm[32] = {0};
        if (fgets(comm, sizeof(comm), cf)) {
            size_t cl = strlen(comm);
            while (cl > 0 && (comm[cl - 1] == '\n' || comm[cl - 1] == '\r')) comm[--cl] = '\0';
            if (strcmp(comm, "Launcher") == 0) {
                target = (pid_t)atoi(de->d_name);
            }
        }
        fclose(cf);
        if (target > 1) break;
    }
    closedir(pd);
    if (target > 1) {
        hkd_log("Tier-2 P-gear soft-restart Launcher pid=%d", (int)target);
        kill(target, SIGTERM);
        for (int i = 0; i < 15; ++i) {
            if (kill(target, 0) != 0 && errno == ESRCH) break;
            struct timespec ts = { 0, 100000000L };
            nanosleep(&ts, NULL);
        }
        if (kill(target, 0) == 0) kill(target, SIGKILL);
    }
}

static void reap_children(void) {
    int st = 0;
    pid_t pid;
    while ((pid = waitpid(-1, &st, WNOHANG)) > 0) {
        if (pid == g_shell_pid) {
            g_shell_pid = -1;
        } else if (pid == g_theme_pid) {
            g_theme_pid = -1;
            clear_theme_bridge_shm();
            if (!g_theme_stopping && (!WIFEXITED(st) || WEXITSTATUS(st) != 0)) {
                uint64_t now = hk_monotonic_ms();
                g_theme_crash_ms[g_theme_crash_idx % 3] = now;
                g_theme_crash_idx++;
                int recent = 0;
                for (int i = 0; i < 3; ++i) {
                    if (g_theme_crash_ms[i] != 0 && now >= g_theme_crash_ms[i] &&
                        (now - g_theme_crash_ms[i]) <= 30000ULL) {
                        ++recent;
                    }
                }
                if (recent >= 3) {
                    hkd_log("theme %s crashed 3x in 30s -> auto fallback to stock", g_theme_running_id);
                    write_active_theme("stock");
                    snprintf(g_theme_running_id, sizeof(g_theme_running_id), "stock");
                    g_theme_respawn_at_ms = 0;
                } else {
                    hkd_log("theme %s exited abnormally (%d/3 in 30s); will respawn after 800ms",
                            g_theme_running_id, recent);
                    g_theme_respawn_at_ms = now + 800ULL;
                }
            }
        }
    }
}

static pid_t read_shell_pid(void) {
    reap_children();
    if (g_shell_pid > 0 && kill(g_shell_pid, 0) == 0) return g_shell_pid;
    FILE *fp = fopen(HK_SHELL_PID_PATH, "rb");
    if (!fp) return -1;
    int p = -1;
    if (fscanf(fp, "%d", &p) == 1 && p > 1 && kill((pid_t)p, 0) == 0) {
        fclose(fp);
        g_shell_pid = (pid_t)p;
        return g_shell_pid;
    }
    fclose(fp);
    return -1;
}

static int g_prewarm_next = 0;

static void ensure_shell_running(int send_wake_sig) {
    pid_t alive = read_shell_pid();
    if (alive > 0) {
        if (send_wake_sig) kill(alive, SIGUSR1);
        return;
    }

    char shell_bin[320];
    int standalone = 0;
    snprintf(shell_bin, sizeof(shell_bin), "%s/bin/hk-shell", g_root);
    if (access(shell_bin, X_OK) == 0) {
        standalone = 1;
    } else {
        resolve_installer(shell_bin, sizeof(shell_bin));
        if (access(shell_bin, X_OK) != 0) return;
    }

    char env_root[320];
    snprintf(env_root, sizeof(env_root), "HARUKAZE_ROOT=%s", g_root);
    char env_prewarm[24];
    snprintf(env_prewarm, sizeof(env_prewarm), "HK_PREWARM=%d", g_prewarm_next ? 1 : 0);
    g_prewarm_next = 0;
    char *envp[] = {
        "PATH=/usr/local/bin:/bin:/sbin:/usr/bin:/usr/sbin:/application/bin",
        "LD_LIBRARY_PATH=/usr/local/lib:/usr/local/qt/lib:/lib:/usr/lib:/application/lib",
        "HOME=/tmp",
        "QT_QPA_PLATFORM=offscreen",
        "QT_QPA_PLATFORM_PLUGIN_PATH=/usr/local/qt/plugins",
        "QT_QPA_FONTDIR=/application/fonts",
        env_prewarm,
        env_root,
        NULL
    };
    char *argv_standalone[] = { shell_bin, NULL };
    char *argv_multicall[]  = { shell_bin, "--shell", NULL };

    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        /* Run UI shell at nice +5 so NAND/PNG/gzip work never starves Launcher CAN/MCUCOM */
        setpriority(PRIO_PROCESS, 0, 5);
        hk_close_fds_from(3);
        execve(shell_bin, standalone ? argv_standalone : argv_multicall, envp);
        _exit(127);
    }
    if (pid > 0) {
        g_shell_pid = pid;
        hkd_log("spawned hk-shell pid=%d bin=%s", (int)pid, shell_bin);
    }
}

static void setup_ctl_fifo(void) {
    struct stat st;
    if (lstat(HK_CTL_FIFO_PATH, &st) == 0 && !S_ISFIFO(st.st_mode)) {
        unlink(HK_CTL_FIFO_PATH);
    }
    mkfifo(HK_CTL_FIFO_PATH, 0600);
    chmod(HK_CTL_FIFO_PATH, 0600);
    g_ctl_fd = open(HK_CTL_FIFO_PATH, O_RDWR | O_NONBLOCK | O_CLOEXEC);
}

static void drain_ctl_fifo(void) {
    if (g_ctl_fd < 0) return;
    char buf[32];
    ssize_t n;
    int want_start = 0, want_kill_fg = 0, want_hide = 0, want_restart = 0;
    int want_theme_wake = 0, want_theme_pause = 0, want_theme_reload = 0, want_launcher_restart = 0;
    while ((n = read(g_ctl_fd, buf, sizeof(buf))) > 0) {
        for (ssize_t i = 0; i < n; ++i) {
            if (buf[i] == 'S') want_start = 1;
            else if (buf[i] == 'K') want_kill_fg = 1;
            else if (buf[i] == 'H') want_hide = 1;
            else if (buf[i] == 'R') want_restart = 1;
            else if (buf[i] == 'T') want_theme_wake = 1;
            else if (buf[i] == 'P') want_theme_pause = 1;
            else if (buf[i] == 'C') want_theme_reload = 1;
            else if (buf[i] == 'X') want_launcher_restart = 1;
        }
    }
    if (want_kill_fg) {
        pid_t p = read_shell_pid();
        if (p > 0) kill(p, SIGUSR2);
    }
    if (want_launcher_restart) {
        soft_restart_launcher_if_parked();
        return;
    }
    if (want_restart) {
        hkd_log("Tier-1 hot restart requested via ctl fifo");
        stop_theme_process();
        {
            pid_t sp = read_shell_pid();
            if (sp > 0) kill(sp, SIGTERM);
        }
        if (g_sfd >= 0) { close(g_sfd); g_sfd = -1; }
        if (g_ctl_fd >= 0) { close(g_ctl_fd); g_ctl_fd = -1; }
        if (g_argv && g_argv[0]) {
            char hkd_bin[320];
            snprintf(hkd_bin, sizeof(hkd_bin), "%s/bin/hkd", g_root);
            execv(hkd_bin, g_argv);
            execv(g_argv[0], g_argv);
            execv("/proc/self/exe", g_argv);
            hkd_log("hot restart execv failed errno=%d", errno);
        }
        return;
    }
    if (want_theme_reload) {
        g_theme_crash_ms[0] = g_theme_crash_ms[1] = g_theme_crash_ms[2] = 0;
        g_theme_respawn_at_ms = 0;
        stop_theme_process();
        ensure_theme_running(0);
    } else if (want_theme_wake) {
        g_theme_crash_ms[0] = g_theme_crash_ms[1] = g_theme_crash_ms[2] = 0;
        g_theme_respawn_at_ms = 0;
        ensure_theme_running(1);
    } else if (want_theme_pause) {
        if (g_theme_pid > 0) kill(g_theme_pid, SIGHUP);
    }
    if (want_start) {
        ensure_shell_running(1);
    } else if (want_hide) {
        pid_t p = read_shell_pid();
        if (p > 0) kill(p, SIGHUP);
    }
}

static void reset_upload(UploadSession *s) {
    if (s->out_fd >= 0) {
        close(s->out_fd);
        s->out_fd = -1;
    }
    if (s->part_path[0] != '\0') {
        unlink(s->part_path);
        s->part_path[0] = '\0';
    }
    s->active = 0;
    s->prepared = 0;
    s->auto_install = 1;
    s->filename[0] = '\0';
    s->expected_size = 0;
    s->received_size = 0;
}

static int is_allowed_p2p_peer(uint32_t host_order_ip) {
    if ((host_order_ip & 0xFF000000U) == 0x7F000000U) return 1;
    if ((host_order_ip & 0xFFFF0000U) == 0xC0A80000U) return 1;
    if ((host_order_ip & 0xFFF00000U) == 0xAC100000U) return 1;
    if ((host_order_ip & 0xFF000000U) == 0x0A000000U) return 1;
    if ((host_order_ip & 0xFFFF0000U) == 0xA9FE0000U) return 1;
    return 0;
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int decode_hex(const char *hex, size_t hex_len, uint8_t *out, size_t out_len) {
    if (hex_len != out_len * 2) return -1;
    for (size_t i = 0; i < out_len; ++i) {
        int hi = hex_val(hex[i * 2]);
        int lo = hex_val(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return -1;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return 0;
}

static int recv_exact(int fd, uint8_t *buf, size_t len) {
    size_t got = 0;
    while (got < len) {
        ssize_t r = recv(fd, buf + got, len - got, 0);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) continue;
            return -1;
        }
        got += (size_t)r;
    }
    return 0;
}

static int send_exact(int fd, const uint8_t *buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t w = send(fd, buf + sent, len - sent, 0);
        if (w <= 0) {
            if (w < 0 && errno == EINTR) continue;
            return -1;
        }
        sent += (size_t)w;
    }
    return 0;
}

static int send_rsp_raw(int fd, uint32_t req_cmd, const char *json, size_t plen) {
    if (plen >= HKTP_MAX_FRAME_LEN) plen = HKTP_MAX_FRAME_LEN - 1;
    uint32_t rsp_cmd = req_cmd | RSP_MASK;
    uint8_t hdr[10];
    hdr[0] = HKTP_MAGIC;
    hdr[1] = HKTP_CHAN_RSP;
    hdr[2] = (uint8_t)(rsp_cmd >> 24);
    hdr[3] = (uint8_t)(rsp_cmd >> 16);
    hdr[4] = (uint8_t)(rsp_cmd >> 8);
    hdr[5] = (uint8_t)(rsp_cmd);
    hdr[6] = (uint8_t)(plen >> 24);
    hdr[7] = (uint8_t)(plen >> 16);
    hdr[8] = (uint8_t)(plen >> 8);
    hdr[9] = (uint8_t)(plen);

    if (send_exact(fd, hdr, sizeof(hdr)) != 0) return -1;
    if (plen > 0 && send_exact(fd, (const uint8_t *)json, plen) != 0) return -1;
    return 0;
}

static int send_rsp_json(int fd, uint32_t req_cmd, const char *fmt, ...) {
    char json[8192];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(json, sizeof(json), fmt, ap);
    va_end(ap);
    if (n < 0) return -1;
    if ((size_t)n >= sizeof(json)) n = (int)(sizeof(json) - 1);
    return send_rsp_raw(fd, req_cmd, json, (size_t)n);
}

static const char *find_json_value(const char *json, const char *key) {
    char pat[80];
    int plen = snprintf(pat, sizeof(pat), "\"%s\"", key);
    if (plen <= 0 || (size_t)plen >= sizeof(pat)) return NULL;
    const char *p = strstr(json, pat);
    if (!p) return NULL;
    p += plen;
    while (*p && isspace((unsigned char)*p)) ++p;
    if (*p != ':') return NULL;
    ++p;
    while (*p && isspace((unsigned char)*p)) ++p;
    return p;
}

static int json_get_str(const char *json, const char *key, char *out, size_t cap) {
    const char *p = find_json_value(json, key);
    if (!p || *p != '"') return -1;
    ++p;
    size_t j = 0;
    while (*p && *p != '"') {
        if (*p == '\\' && p[1] != '\0') ++p;
        if (j + 1 >= cap) return -1;
        out[j++] = *p++;
    }
    if (*p != '"') return -1;
    out[j] = '\0';
    return 0;
}

static int json_get_u64(const char *json, const char *key, uint64_t *out) {
    const char *p = find_json_value(json, key);
    if (!p) return -1;
    if (strncmp(p, "true", 4) == 0) { *out = 1; return 0; }
    if (strncmp(p, "false", 5) == 0) { *out = 0; return 0; }
    if (!isdigit((unsigned char)*p)) return -1;
    char *end = NULL;
    unsigned long long v = strtoull(p, &end, 10);
    if (end == p) return -1;
    *out = (uint64_t)v;
    return 0;
}

static void json_escape(const char *in, char *out, size_t cap) {
    size_t j = 0;
    for (size_t i = 0; in[i] != '\0' && j + 2 < cap; ++i) {
        unsigned char c = (unsigned char)in[i];
        if (c == '"' || c == '\\') {
            if (j + 3 >= cap) break;
            out[j++] = '\\';
            out[j++] = (char)c;
        } else if (c == '\n' || c == '\r' || c == '\t') {
            out[j++] = ' ';
        } else if (c >= 0x20) {
            out[j++] = (char)c;
        }
    }
    out[j] = '\0';
}

static void get_disk_stats(uint64_t *total, uint64_t *used, uint64_t *avail) {
    *total = 0;
    *used = 0;
    *avail = 0;
    struct statvfs st;
    if (statvfs(g_root, &st) != 0) return;
    uint64_t bsize = st.f_frsize ? (uint64_t)st.f_frsize : (uint64_t)st.f_bsize;
    *total = (uint64_t)st.f_blocks * bsize;
    *avail = (uint64_t)st.f_bavail * bsize;
    uint64_t free_all = (uint64_t)st.f_bfree * bsize;
    *used = (*total >= free_all) ? (*total - free_all) : 0;
}

static int valid_hkp_filename(const char *s) {
    size_t len = strlen(s);
    if (len < 5 || len > 64) return 0;
    if (strcmp(s + len - 4, ".hkp") != 0) return 0;
    if (!((s[0] >= 'a' && s[0] <= 'z') || (s[0] >= 'A' && s[0] <= 'Z') ||
          (s[0] >= '0' && s[0] <= '9'))) return 0;
    if (strstr(s, "..") != NULL) return 0;
    for (size_t i = 0; i < len; ++i) {
        char c = s[i];
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                 (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        if (!ok) return 0;
    }
    return 1;
}

static int valid_app_id(const char *s) {
    size_t len = strlen(s);
    if (len < 2 || len > 32) return 0;
    if (!((s[0] >= 'a' && s[0] <= 'z') || (s[0] >= 'A' && s[0] <= 'Z') ||
          (s[0] >= '0' && s[0] <= '9'))) return 0;
    for (size_t i = 0; i < len; ++i) {
        char c = s[i];
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                 (c >= '0' && c <= '9') || c == '-';
        if (!ok) return 0;
    }
    return 1;
}

static int valid_theme_id(const char *s) {
    size_t len = strlen(s);
    if (len < 2 || len > 47) return 0;
    if (strcmp(s, "stock") == 0 || strstr(s, "..") != NULL) return 0;
    if (!((s[0] >= 'a' && s[0] <= 'z') || (s[0] >= 'A' && s[0] <= 'Z') ||
          (s[0] >= '0' && s[0] <= '9'))) return 0;
    for (size_t i = 0; i < len; ++i) {
        char c = s[i];
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                 (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
        if (!ok) return 0;
    }
    return 1;
}

static int json_file_has_id(const char *filename, const char *id) {
    char p[320];
    snprintf(p, sizeof(p), "%s/%s", g_root, filename);
    FILE *fp = fopen(p, "rb");
    if (!fp) return 0;
    char buf[8192];
    size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
    fclose(fp);
    buf[n] = '\0';
    char needle[96];
    snprintf(needle, sizeof(needle), "\"id\":\"%s\"", id);
    if (strstr(buf, needle) != NULL) return 1;
    snprintf(needle, sizeof(needle), "\"id\": \"%s\"", id);
    return strstr(buf, needle) != NULL;
}

/* Delete-only safeguard for core runtime paths and hidden names. */
static int path_is_protected(const char *rel) {
    if (rel == NULL || rel[0] == '\0') return 1;
    char first[HKD_MAX_REL_PATH + 1];
    snprintf(first, sizeof(first), "%s", rel);
    char *slash = strchr(first, '/');
    if (slash != NULL) *slash = '\0';
    if (strcmp(first, "bin") == 0 || strcmp(first, "lib") == 0 ||
        strcmp(first, "run") == 0 || strcmp(first, "apps") == 0 ||
        strcmp(first, "themes") == 0 || strcmp(first, "theme_cfg") == 0 ||
        strcmp(first, "backup") == 0) return 1;
    if (slash == NULL &&
        (strcmp(first, "libharukaze.so") == 0 ||
         strcmp(first, "apps.json") == 0 ||
         strcmp(first, "themes.json") == 0 ||
         strcmp(first, "theme.cfg") == 0 ||
         strcmp(first, "runtime.version") == 0)) return 1;
    char cursor[HKD_MAX_REL_PATH + 1];
    snprintf(cursor, sizeof(cursor), "%s", rel);
    char *p = cursor;
    while (*p != '\0') {
        char *s = strchr(p, '/');
        int last = (s == NULL);
        if (s != NULL) *s = '\0';
        if (p[0] == '.') return 1;
        if (last) break;
        p = s + 1;
    }
    return 0;
}

static int valid_path_segments(const char *rel) {
    const char *p = rel;
    while (*p != '\0') {
        const char *s = strchr(p, '/');
        size_t seg_len = s ? (size_t)(s - p) : strlen(p);
        if (seg_len == 0 || seg_len > 64) return 0;
        if ((seg_len == 1 && p[0] == '.') ||
            (seg_len == 2 && p[0] == '.' && p[1] == '.')) return 0;
        if (!s) break;
        p = s + 1;
    }
    return 1;
}

static int valid_file_relative_path(const char *rel, int for_write) {
    (void)for_write;
    if (rel == NULL) return 0;
    size_t len = strlen(rel);
    if (len == 0 || len >= HKD_MAX_REL_PATH) return 0;
    if (rel[0] == '/' || rel[len - 1] == '/') return 0;
    if (strstr(rel, "..") != NULL || strchr(rel, '\\') != NULL || strchr(rel, ':') != NULL) return 0;
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)rel[i];
        if (c < 0x20 || c == 0x7f) return 0;
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                 (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-' || c == '/';
        if (!ok) return 0;
        if (c == '/' && i > 0 && rel[i - 1] == '/') return 0;
    }

    return valid_path_segments(rel);
}

static int resolve_file_path(const char *rel, int for_write, char *out, size_t cap) {
    if (!valid_file_relative_path(rel, for_write)) return -1;
    char cursor[HKD_MAX_REL_PATH + 1];
    snprintf(cursor, sizeof(cursor), "%s", rel);
    int written = snprintf(out, cap, "%s", g_root);
    if (written < 0 || (size_t)written >= cap) return -1;
    size_t used = (size_t)written;
    struct stat rst;
    if (lstat(out, &rst) != 0 || S_ISLNK(rst.st_mode) || !S_ISDIR(rst.st_mode)) return -1;

    char *p = cursor;
    while (*p != '\0') {
        char *slash = strchr(p, '/');
        int last = (slash == NULL);
        if (slash != NULL) *slash = '\0';
        size_t comp_len = strlen(p);
        if (comp_len == 0 || comp_len > 64 ||
            strcmp(p, ".") == 0 || strcmp(p, "..") == 0) return -1;
        int n = snprintf(out + used, cap - used, "/%s", p);
        if (n < 0 || (size_t)n >= cap - used) return -1;
        used += (size_t)n;

        struct stat st;
        if (lstat(out, &st) == 0) {
            if (S_ISLNK(st.st_mode)) return -1;
            if (last) {
                if (!S_ISREG(st.st_mode)) return -1;
            } else if (!S_ISDIR(st.st_mode)) {
                return -1;
            }
        } else if (errno != ENOENT) {
            return -1;
        } else if (!last) {
            if (!for_write || mkdir(out, 0755) != 0) return -1;
        }
        if (last) break;
        p = slash + 1;
    }
    return 0;
}

static int valid_file_rel_dir(const char *rel) {
    if (rel == NULL || rel[0] == '\0') return 1;
    size_t len = strlen(rel);
    if (len >= HKD_MAX_REL_PATH || rel[0] == '/' || rel[len - 1] == '/') return 0;
    if (strstr(rel, "..") != NULL || strstr(rel, "//") != NULL ||
        strchr(rel, '\\') != NULL || strchr(rel, ':') != NULL) return 0;
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)rel[i];
        if (c < 0x20 || c == 0x7f) return 0;
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                 (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-' || c == '/';
        if (!ok) return 0;
        if (c == '/' && i > 0 && rel[i - 1] == '/') return 0;
    }
    return valid_path_segments(rel);
}

static int resolve_dir_path(const char *rel, char *out, size_t cap) {
    if (!valid_file_rel_dir(rel)) return -1;
    int written = snprintf(out, cap, "%s", g_root);
    if (written < 0 || (size_t)written >= cap) return -1;
    size_t used = (size_t)written;
    if (rel == NULL || rel[0] == '\0') {
        struct stat st;
        if (lstat(out, &st) != 0 || S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) return -1;
        return 0;
    }
    char cursor[HKD_MAX_REL_PATH + 1];
    snprintf(cursor, sizeof(cursor), "%s", rel);
    char *p = cursor;
    while (*p != '\0') {
        char *slash = strchr(p, '/');
        if (slash != NULL) *slash = '\0';
        size_t comp_len = strlen(p);
        if (comp_len == 0 || comp_len > 64 || strcmp(p, ".") == 0 || strcmp(p, "..") == 0) return -1;
        int n = snprintf(out + used, cap - used, "/%s", p);
        if (n < 0 || (size_t)n >= cap - used) return -1;
        used += (size_t)n;
        struct stat st;
        if (lstat(out, &st) != 0 || S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) return -1;
        if (slash == NULL) break;
        p = slash + 1;
    }
    return 0;
}

/* Resolve a directory for MKDIR: ancestors must exist as real dirs;
 * the final component may be absent and will be created by the caller. */
static int resolve_dir_path_for_mkdir(const char *rel, char *out, size_t cap) {
    if (!valid_file_rel_dir(rel)) return -1;
    int written = snprintf(out, cap, "%s", g_root);
    if (written < 0 || (size_t)written >= cap) return -1;
    size_t used = (size_t)written;
    struct stat rst;
    if (lstat(out, &rst) != 0 || S_ISLNK(rst.st_mode) || !S_ISDIR(rst.st_mode)) return -1;
    if (rel == NULL || rel[0] == '\0') return -1;

    char cursor[HKD_MAX_REL_PATH + 1];
    snprintf(cursor, sizeof(cursor), "%s", rel);
    char *p = cursor;
    while (*p != '\0') {
        char *slash = strchr(p, '/');
        int last = (slash == NULL);
        if (slash != NULL) *slash = '\0';
        size_t comp_len = strlen(p);
        if (comp_len == 0 || comp_len > 64 ||
            strcmp(p, ".") == 0 || strcmp(p, "..") == 0) return -1;
        int n = snprintf(out + used, cap - used, "/%s", p);
        if (n < 0 || (size_t)n >= cap - used) return -1;
        used += (size_t)n;
        struct stat st;
        if (lstat(out, &st) == 0) {
            if (S_ISLNK(st.st_mode)) return -1;
            if (!S_ISDIR(st.st_mode)) return -1;
        } else if (errno != ENOENT) {
            return -1;
        } else if (mkdir(out, 0755) != 0) {
            return -1;
        }
        if (last) break;
        p = slash + 1;
    }
    return 0;
}

/* Resolve an existing regular file or directory for DELETE, refusing
 * any symlink component and any protected runtime path. */
static int resolve_existing_path(const char *rel, int for_write, char *out, size_t cap) {
    if (!valid_file_relative_path(rel, for_write)) return -1;
    char cursor[HKD_MAX_REL_PATH + 1];
    snprintf(cursor, sizeof(cursor), "%s", rel);
    int written = snprintf(out, cap, "%s", g_root);
    if (written < 0 || (size_t)written >= cap) return -1;
    size_t used = (size_t)written;
    char *p = cursor;
    while (*p != '\0') {
        char *slash = strchr(p, '/');
        int last = (slash == NULL);
        if (slash != NULL) *slash = '\0';
        size_t comp_len = strlen(p);
        if (comp_len == 0 || comp_len > 64) return -1;
        if (for_write && p[0] == '.') return -1;
        int n = snprintf(out + used, cap - used, "/%s", p);
        if (n < 0 || (size_t)n >= cap - used) return -1;
        used += (size_t)n;
        struct stat st;
        if (lstat(out, &st) != 0) return -1;
        if (S_ISLNK(st.st_mode)) return -1;
        if (last) {
            if (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) return -1;
        } else if (!S_ISDIR(st.st_mode)) {
            return -1;
        }
        if (last) break;
        p = slash + 1;
    }
    return 0;
}

static int remove_tree_no_follow(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return -1;
    if (S_ISLNK(st.st_mode)) return -2;
    if (!S_ISDIR(st.st_mode)) return unlink(path) == 0 ? 0 : -1;
    DIR *d = opendir(path);
    if (d == NULL) return -1;
    struct dirent *de;
    int rc = 0;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        char child[1024];
        int n = snprintf(child, sizeof(child), "%s/%s", path, de->d_name);
        if (n < 0 || (size_t)n >= sizeof(child)) { rc = -1; break; }
        rc = remove_tree_no_follow(child);
        if (rc != 0) break;
    }
    closedir(d);
    if (rc != 0) return rc;
    return rmdir(path) == 0 ? 0 : -1;
}

static void json_append_escaped(char *buf, size_t cap, size_t *used, const char *s) {
    for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; ++p) {
        if (*used + 7 >= cap) return;
        if (*p == '"' || *p == '\\') {
            buf[(*used)++] = '\\';
            buf[(*used)++] = (char)*p;
        } else if (*p < 0x20 || *p == 0x7f) {
            buf[(*used)++] = '?';
        } else {
            buf[(*used)++] = (char)*p;
        }
    }
}

struct HkdListEntry { char name[65]; int dir; uint64_t size; };

static int cmp_hkd_list_entry(const void *a, const void *b) {
    const struct HkdListEntry *x = (const struct HkdListEntry *)a;
    const struct HkdListEntry *y = (const struct HkdListEntry *)b;
    if (x->dir != y->dir) return x->dir ? -1 : 1;
    return strcmp(x->name, y->name);
}

static int handle_file_list(int fd, const char *json) {
    char rel[HKD_MAX_REL_PATH + 1] = {0};
    if (find_json_value(json, "path") != NULL &&
        json_get_str(json, "path", rel, sizeof(rel)) != 0) {
        return send_rsp_json(fd, CMD_FILE_LIST, "{\"code\":\"2\",\"msg\":\"invalid path\"}");
    }
    char root[640];
    if (resolve_dir_path(rel, root, sizeof(root)) != 0) {
        return send_rsp_json(fd, CMD_FILE_LIST,
                             "{\"code\":\"5\",\"msg\":\"directory not found or unsafe\"}");
    }
    DIR *dir = opendir(root);
    if (dir == NULL) {
        return send_rsp_json(fd, CMD_FILE_LIST, "{\"code\":\"5\",\"msg\":\"opendir failed\"}");
    }
    static struct HkdListEntry entries[256];
    size_t count = 0;
    struct dirent *de;
    while ((de = readdir(dir)) != NULL && count < 256) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        if (strlen(de->d_name) >= sizeof(entries[0].name)) continue;
        char full[720];
        int n = snprintf(full, sizeof(full), "%s/%s", root, de->d_name);
        if (n < 0 || (size_t)n >= sizeof(full)) continue;
        struct stat st;
        if (lstat(full, &st) != 0 || S_ISLNK(st.st_mode)) continue;
        if (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode)) continue;
        struct HkdListEntry *e = &entries[count++];
        snprintf(e->name, sizeof(e->name), "%s", de->d_name);
        e->dir = S_ISDIR(st.st_mode) ? 1 : 0;
        e->size = e->dir ? 0 : (uint64_t)st.st_size;
    }
    closedir(dir);
    qsort(entries, count, sizeof(entries[0]), cmp_hkd_list_entry);

    static char out[HKTP_MAX_FRAME_LEN];
    size_t used = 0;
    const char *head = "{\"code\":\"1\",\"path\":\"";
    size_t hlen = strlen(head);
    memcpy(out, head, hlen); used = hlen;
    json_append_escaped(out, sizeof(out) - 32, &used, rel);
    const char *tail = "\",\"entries\":[";
    size_t tlen = strlen(tail);
    memcpy(out + used, tail, tlen); used += tlen;
    for (size_t i = 0; i < count; ++i) {
        char item[256];
        size_t iused = 0;
        if (i > 0) item[iused++] = ',';
        memcpy(item + iused, "{\"n\":\"", 6); iused += 6;
        json_append_escaped(item, sizeof(item) - 64, &iused, entries[i].name);
        int n = snprintf(item + iused, sizeof(item) - iused, "\",\"d\":%s,\"s\":%llu}",
                         entries[i].dir ? "true" : "false",
                         (unsigned long long)entries[i].size);
        if (n < 0 || (size_t)n >= sizeof(item) - iused) break;
        iused += (size_t)n;
        if (used + iused + 3 >= sizeof(out)) break;
        memcpy(out + used, item, iused);
        used += iused;
    }
    out[used++] = ']';
    out[used++] = '}';
    out[used] = '\0';
    return send_rsp_raw(fd, CMD_FILE_LIST, out, used);
}

static int handle_file_mkdir(int fd, const char *json) {
    char rel[HKD_MAX_REL_PATH + 1] = {0};
    if (json_get_str(json, "path", rel, sizeof(rel)) != 0 || rel[0] == '\0') {
        return send_rsp_json(fd, CMD_FILE_MKDIR,
                             "{\"code\":\"2\",\"msg\":\"invalid directory\"}");
    }
    char full[640];
    if (resolve_dir_path_for_mkdir(rel, full, sizeof(full)) != 0) {
        return send_rsp_json(fd, CMD_FILE_MKDIR,
                             "{\"code\":\"2\",\"msg\":\"directory path unsafe\"}");
    }
    hkd_log("file mkdir path=%s", rel);
    return send_rsp_json(fd, CMD_FILE_MKDIR, "{\"code\":\"1\",\"path\":\"%s\"}", rel);
}

static int handle_file_delete(int fd, const char *json) {
    char rel[HKD_MAX_REL_PATH + 1] = {0};
    if (json_get_str(json, "path", rel, sizeof(rel)) != 0 || rel[0] == '\0' ||
        path_is_protected(rel)) {
        return send_rsp_json(fd, CMD_FILE_DELETE,
                             "{\"code\":\"2\",\"msg\":\"invalid or protected path\"}");
    }
    char full[640];
    if (resolve_existing_path(rel, 1, full, sizeof(full)) != 0) {
        return send_rsp_json(fd, CMD_FILE_DELETE,
                             "{\"code\":\"2\",\"msg\":\"path invalid or unsafe\"}");
    }
    int rc = remove_tree_no_follow(full);
    if (rc == -2) {
        return send_rsp_json(fd, CMD_FILE_DELETE,
                             "{\"code\":\"2\",\"msg\":\"symlink rejected\"}");
    }
    if (rc != 0) {
        return send_rsp_json(fd, CMD_FILE_DELETE,
                             "{\"code\":\"5\",\"msg\":\"delete failed\"}");
    }
    hkd_log("file delete path=%s", rel);
    return send_rsp_json(fd, CMD_FILE_DELETE, "{\"code\":\"1\",\"path\":\"%s\"}", rel);
}

static void reset_file_upload(FileSession *s) {
    if (s->out_fd >= 0) {
        close(s->out_fd);
        s->out_fd = -1;
    }
    if (s->part_path[0] != '\0') {
        unlink(s->part_path);
        s->part_path[0] = '\0';
    }
    s->active = 0;
    s->rel_path[0] = '\0';
    s->final_path[0] = '\0';
    s->expected_size = 0;
    s->received_size = 0;
}

static int run_installer(const char *arg1, const char *arg2, char *out_msg, size_t out_cap) {
    char bin[320];
    resolve_installer(bin, sizeof(bin));
    int pipefd[2];
    if (pipe(pipefd) != 0) {
        snprintf(out_msg, out_cap, "E_IO: pipe failed");
        return -1;
    }

    char env_ld[] = "LD_LIBRARY_PATH=/tmp/sp/usr/local/qt/lib:/tmp/sp/usr/local/lib:/usr/local/qt/lib:/usr/local/lib";
    char env_root[320];
    snprintf(env_root, sizeof(env_root), "HARUKAZE_ROOT=%s", g_root);
    char *envp[3] = { env_ld, env_root, NULL };

    char a0[320], a1[320], a2[384];
    snprintf(a0, sizeof(a0), "%s", bin);
    snprintf(a1, sizeof(a1), "%s", arg1);
    if (arg2) snprintf(a2, sizeof(a2), "%s", arg2);
    char *argv[4] = { a0, a1, arg2 ? a2 : NULL, NULL };

    pid_t pid = fork();
    if (pid == 0) {
        setpriority(PRIO_PROCESS, 0, 5);
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        dup2(pipefd[1], STDERR_FILENO);
        close(pipefd[1]);
        hk_close_fds_from(3);
        execve(bin, argv, envp);
        _exit(127);
    }
    close(pipefd[1]);
    if (pid < 0) {
        close(pipefd[0]);
        snprintf(out_msg, out_cap, "E_IO: fork failed");
        return -1;
    }

    size_t got = 0;
    while (got + 1 < out_cap) {
        ssize_t r = read(pipefd[0], out_msg + got, out_cap - 1 - got);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) continue;
            break;
        }
        got += (size_t)r;
    }
    out_msg[got] = '\0';
    close(pipefd[0]);

    while (got > 0 && (out_msg[got - 1] == '\n' || out_msg[got - 1] == '\r' || out_msg[got - 1] == ' ')) {
        out_msg[--got] = '\0';
    }

    int st = 0;
    waitpid(pid, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

#ifndef HK_RUNTIME_VERSION
#define HK_RUNTIME_VERSION ""
#endif

static void read_runtime_version(char *out, size_t cap) {
    if (cap == 0) return;
    out[0] = '\0';
    char ver_path[320];
    snprintf(ver_path, sizeof(ver_path), "%s/runtime.version", g_root);
    FILE *vf = fopen(ver_path, "rb");
    if (vf) {
        char buf[64];
        size_t n = fread(buf, 1, sizeof(buf) - 1, vf);
        fclose(vf);
        buf[n] = '\0';
        size_t start = 0;
        while (start < n && isspace((unsigned char)buf[start])) ++start;
        size_t end = n;
        while (end > start && isspace((unsigned char)buf[end - 1])) --end;
        size_t w = 0;
        int valid = (end > start);
        for (size_t i = start; i < end && w + 1 < cap; ++i) {
            unsigned char c = (unsigned char)buf[i];
            if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                (c >= 'A' && c <= 'Z') || c == '.' || c == '_' || c == '-') {
                out[w++] = (char)c;
            } else {
                valid = 0;
                break;
            }
        }
        if (valid && w > 0) {
            out[w] = '\0';
            return;
        }
        out[0] = '\0';
    }
    if (HK_RUNTIME_VERSION[0] != '\0') {
        snprintf(out, cap, "%s", HK_RUNTIME_VERSION);
    }
}

static int handle_status(int fd) {
    uint64_t total = 0, used = 0, avail = 0;
    get_disk_stats(&total, &used, &avail);

    char rt_ver[33];
    read_runtime_version(rt_ver, sizeof(rt_ver));

    char inbox_json[2048];
    size_t ipos = 0;
    inbox_json[ipos++] = '[';
    char inbox_dir[320];
    snprintf(inbox_dir, sizeof(inbox_dir), "%s/inbox", g_root);
    DIR *d = opendir(inbox_dir);
    int first = 1;
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (!valid_hkp_filename(de->d_name)) continue;
            char esc[128];
            json_escape(de->d_name, esc, sizeof(esc));
            int need = snprintf(NULL, 0, "%s\"%s\"", first ? "" : ",", esc);
            if (need > 0 && ipos + (size_t)need + 2 < sizeof(inbox_json)) {
                ipos += (size_t)snprintf(inbox_json + ipos, sizeof(inbox_json) - ipos,
                                         "%s\"%s\"", first ? "" : ",", esc);
                first = 0;
            }
        }
        closedir(d);
    }
    inbox_json[ipos++] = ']';
    inbox_json[ipos] = '\0';

    char reg_json[4096];
    strcpy(reg_json, "{\"schema\":1,\"apps\":[]}");
    char apps_path[320];
    snprintf(apps_path, sizeof(apps_path), "%s/apps.json", g_root);
    FILE *af = fopen(apps_path, "rb");
    if (af) {
        size_t n = fread(reg_json, 1, sizeof(reg_json) - 1, af);
        fclose(af);
        if (n > 0) {
            reg_json[n] = '\0';
            for (size_t i = 0; i < n; ++i) {
                if (reg_json[i] == '\n' || reg_json[i] == '\r') reg_json[i] = ' ';
            }
        } else {
            strcpy(reg_json, "{\"schema\":1,\"apps\":[]}");
        }
    }

    char active_theme[48];
    read_active_theme(active_theme, sizeof(active_theme));
    char active_esc[96];
    json_escape(active_theme, active_esc, sizeof(active_esc));

    char themes_json[2048];
    strcpy(themes_json, "[]");
    char themes_path[320];
    snprintf(themes_path, sizeof(themes_path), "%s/themes.json", g_root);
    FILE *tf = fopen(themes_path, "rb");
    if (tf) {
        char raw_t[2048] = {0};
        size_t tn = fread(raw_t, 1, sizeof(raw_t) - 1, tf);
        fclose(tf);
        raw_t[tn] = '\0';
        const char *arr = strstr(raw_t, "\"themes\"");
        if (arr) {
            const char *lb = strchr(arr, '[');
            const char *rb = lb ? strrchr(lb, ']') : NULL;
            if (lb && rb && rb > lb && (size_t)(rb - lb + 1) < sizeof(themes_json)) {
                size_t alen = (size_t)(rb - lb + 1);
                memcpy(themes_json, lb, alen);
                themes_json[alen] = '\0';
                for (size_t i = 0; i < alen; ++i) {
                    if (themes_json[i] == '\n' || themes_json[i] == '\r') themes_json[i] = ' ';
                }
            }
        }
    }

    return send_rsp_json(
        fd, CMD_STATUS,
        "{\"code\":\"1\",\"protocol\":\"HKTP/1\",\"version\":\"1.2\",\"runtime_version\":\"%s\",\"port\":%d,"
        "\"total_bytes\":%llu,\"used_bytes\":%llu,\"avail_bytes\":%llu,"
        "\"inbox\":%s,\"registry\":%s,\"active_theme\":\"%s\",\"themes\":%s}",
        rt_ver,
        g_port,
        (unsigned long long)total,
        (unsigned long long)used,
        (unsigned long long)avail,
        inbox_json,
        reg_json,
        active_esc,
        themes_json);
}

static int handle_start(int fd, UploadSession *s, const char *json) {
    reset_upload(s);

    char fn[128] = {0};
    char sha_hex[128] = {0};
    uint64_t fsize = 0;
    uint64_t inst = 1;

    if (json_get_str(json, "fileName", fn, sizeof(fn)) != 0 || !valid_hkp_filename(fn)) {
        return send_rsp_json(fd, CMD_START,
                             "{\"code\":\"2\",\"msg\":\"invalid .hkp fileName\"}");
    }
    if (json_get_u64(json, "fileSize", &fsize) != 0 || fsize == 0 || fsize > HKD_MAX_PKG_SIZE) {
        return send_rsp_json(fd, CMD_START,
                             "{\"code\":\"3\",\"msg\":\"fileSize must be 1..8388608\"}");
    }
    if (json_get_str(json, "sha256", sha_hex, sizeof(sha_hex)) != 0 ||
        strlen(sha_hex) != 64 || decode_hex(sha_hex, 64, s->expected_sha, 32) != 0) {
        return send_rsp_json(fd, CMD_START,
                             "{\"code\":\"2\",\"msg\":\"invalid sha256\"}");
    }
    if (json_get_u64(json, "install", &inst) == 0) {
        s->auto_install = (inst != 0) ? 1 : 0;
    }

    uint64_t total = 0, used = 0, avail = 0;
    get_disk_stats(&total, &used, &avail);
    if (avail > 0 && avail < fsize + HKD_MIN_FREE_HEADROOM) {
        return send_rsp_json(fd, CMD_START,
                             "{\"code\":\"4\",\"msg\":\"insufficient userdata free space\",\"avail_bytes\":%llu}",
                             (unsigned long long)avail);
    }

    char tmp_dir[320], inbox_dir[320];
    snprintf(tmp_dir, sizeof(tmp_dir), "%s/tmp", g_root);
    snprintf(inbox_dir, sizeof(inbox_dir), "%s/inbox", g_root);
    mkdir(g_root, 0755);
    mkdir(tmp_dir, 0755);
    mkdir(inbox_dir, 0755);

    snprintf(s->part_path, sizeof(s->part_path), "%s/up.part", tmp_dir);
    unlink(s->part_path);
    s->out_fd = open(s->part_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (s->out_fd < 0) {
        s->part_path[0] = '\0';
        return send_rsp_json(fd, CMD_START, "{\"code\":\"5\",\"msg\":\"cannot open staging file\"}");
    }

    snprintf(s->filename, sizeof(s->filename), "%s", fn);
    s->expected_size = fsize;
    s->received_size = 0;
    s->active = 1;
    s->prepared = 0;
    hkd_log("start file=%s size=%llu install=%d", s->filename,
            (unsigned long long)s->expected_size, s->auto_install);
    return send_rsp_json(fd, CMD_START, "{\"code\":\"1\",\"chunk\":%u}", HKTP_MAX_FRAME_LEN);
}

static int handle_prepare(int fd, UploadSession *s) {
    if (!s->active || s->out_fd < 0) {
        return send_rsp_json(fd, CMD_PREPARE, "{\"code\":\"2\",\"msg\":\"START required first\"}");
    }
    if (lseek(s->out_fd, 0, SEEK_SET) < 0 || ftruncate(s->out_fd, 0) != 0) {
        reset_upload(s);
        return send_rsp_json(fd, CMD_PREPARE, "{\"code\":\"5\",\"msg\":\"staging reset failed\"}");
    }
    hk_sha256_init(&s->sha_ctx);
    s->received_size = 0;
    s->prepared = 1;
    return send_rsp_json(fd, CMD_PREPARE, "{\"code\":\"1\"}");
}

static int handle_data_chunk(UploadSession *s, const uint8_t *data, uint32_t len) {
    if (!s->active || !s->prepared || s->out_fd < 0) return -1;
    if (len == 0 || s->received_size + len > s->expected_size) {
        reset_upload(s);
        return -1;
    }
    hk_sha256_update(&s->sha_ctx, data, len);
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(s->out_fd, data + off, len - off);
        if (w <= 0) {
            if (w < 0 && errno == EINTR) continue;
            reset_upload(s);
            return -1;
        }
        off += (size_t)w;
    }
    s->received_size += len;
    return 0;
}

static int handle_end(int fd, UploadSession *s) {
    if (!s->active || !s->prepared || s->out_fd < 0) {
        reset_upload(s);
        return send_rsp_json(fd, CMD_END, "{\"code\":\"2\",\"msg\":\"no prepared upload\"}");
    }
    if (s->received_size != s->expected_size) {
        uint64_t got = s->received_size, want = s->expected_size;
        reset_upload(s);
        return send_rsp_json(fd, CMD_END,
                             "{\"code\":\"6\",\"msg\":\"size mismatch\",\"received\":%llu,\"expected\":%llu}",
                             (unsigned long long)got, (unsigned long long)want);
    }

    uint8_t actual_sha[32];
    hk_sha256_final(&s->sha_ctx, actual_sha);
    fsync(s->out_fd);
    close(s->out_fd);
    s->out_fd = -1;

    uint8_t diff = 0;
    for (int i = 0; i < 32; ++i) diff |= actual_sha[i] ^ s->expected_sha[i];
    if (diff != 0) {
        hkd_log("sha256 mismatch file=%s", s->filename);
        reset_upload(s);
        return send_rsp_json(fd, CMD_END, "{\"code\":\"7\",\"msg\":\"sha256 mismatch\"}");
    }

    char dst_path[400];
    snprintf(dst_path, sizeof(dst_path), "%s/inbox/%s", g_root, s->filename);
    if (rename(s->part_path, dst_path) != 0) {
        reset_upload(s);
        return send_rsp_json(fd, CMD_END, "{\"code\":\"5\",\"msg\":\"rename to inbox failed\"}");
    }
    s->part_path[0] = '\0';

    char fn_copy[128];
    snprintf(fn_copy, sizeof(fn_copy), "%s", s->filename);
    uint64_t fsize = s->expected_size;
    int do_inst = s->auto_install;
    reset_upload(s);

    uint64_t total = 0, used = 0, avail = 0;
    if (!do_inst) {
        get_disk_stats(&total, &used, &avail);
        hkd_log("staged %s (%llu B)", fn_copy, (unsigned long long)fsize);
        pid_t sp = read_shell_pid();
        if (sp > 0) kill(sp, SIGUSR1);
        return send_rsp_json(fd, CMD_END,
                             "{\"code\":\"1\",\"staged\":true,\"installed\":false,"
                             "\"file\":\"%s\",\"size\":%llu,\"avail_bytes\":%llu}",
                             fn_copy, (unsigned long long)fsize, (unsigned long long)avail);
    }

    char msg[512] = {0};
    int rc = run_installer("--force", dst_path, msg, sizeof(msg));
    char esc[640];
    json_escape(msg, esc, sizeof(esc));
    get_disk_stats(&total, &used, &avail);
    hkd_log("install %s (%llu B) rc=%d out=%s", fn_copy, (unsigned long long)fsize, rc, esc);
    pid_t sp = read_shell_pid();
    if (sp > 0) kill(sp, SIGUSR1);
    if (rc == 0) {
        return send_rsp_json(fd, CMD_END,
                             "{\"code\":\"1\",\"installed\":true,\"file\":\"%s\",\"size\":%llu,"
                             "\"detail\":\"%s\",\"avail_bytes\":%llu}",
                             fn_copy, (unsigned long long)fsize, esc, (unsigned long long)avail);
    }
    return send_rsp_json(fd, CMD_END,
                         "{\"code\":\"8\",\"installed\":false,\"file\":\"%s\",\"msg\":\"%s\"}",
                         fn_copy, esc[0] ? esc : "hk-install failed");
}

static int handle_uninstall(int fd, const char *json) {
    char app_id[64] = {0};
    char kind[24] = {0};
    if (json_get_str(json, "appId", app_id, sizeof(app_id)) != 0) {
        return send_rsp_json(fd, CMD_UNINSTALL, "{\"code\":\"2\",\"msg\":\"invalid appId\"}");
    }
    json_get_str(json, "kind", kind, sizeof(kind));
    int is_theme = 0;
    if (strcmp(kind, "theme") == 0) {
        is_theme = 1;
    } else if (kind[0] == '\0') {
        if (strchr(app_id, '.') != NULL) {
            is_theme = 1;
        } else if (!json_file_has_id("apps.json", app_id) &&
                   json_file_has_id("themes.json", app_id)) {
            is_theme = 1;
        }
    } else if (strcmp(kind, "app") != 0 && strcmp(kind, "process") != 0) {
        return send_rsp_json(fd, CMD_UNINSTALL, "{\"code\":\"2\",\"msg\":\"invalid kind\"}");
    }

    if (is_theme ? !valid_theme_id(app_id) : !valid_app_id(app_id)) {
        return send_rsp_json(fd, CMD_UNINSTALL, "{\"code\":\"2\",\"msg\":\"invalid appId\"}");
    }
    char msg[512] = {0};
    int rc = run_installer(is_theme ? "--uninstall-theme" : "--uninstall", app_id, msg, sizeof(msg));
    if (rc == 0 && is_theme) {
        ensure_theme_running(0);
    }
    char esc[640];
    json_escape(msg, esc, sizeof(esc));
    uint64_t total = 0, used = 0, avail = 0;
    get_disk_stats(&total, &used, &avail);
    hkd_log("uninstall %s%s rc=%d out=%s", is_theme ? "theme:" : "", app_id, rc, esc);
    pid_t sp = read_shell_pid();
    if (sp > 0) kill(sp, SIGUSR1);
    if (rc == 0) {
        return send_rsp_json(fd, CMD_UNINSTALL,
                             "{\"code\":\"1\",\"uninstalled\":\"%s\",\"kind\":\"%s\",\"detail\":\"%s\",\"avail_bytes\":%llu}",
                             app_id, is_theme ? "theme" : "process", esc, (unsigned long long)avail);
    }
    return send_rsp_json(fd, CMD_UNINSTALL,
                         "{\"code\":\"8\",\"msg\":\"%s\"}", esc[0] ? esc : "uninstall failed");
}

static void write_state(const char *peer, const char *phase, int pct, const char *last) {
    char dir[320], tmp[352], dst[352];
    snprintf(dir, sizeof(dir), "%s/run", g_root);
    mkdir(dir, 0755);
    snprintf(tmp, sizeof(tmp), "%s/st.tmp", dir);
    snprintf(dst, sizeof(dst), "%s/hkd.state", dir);
    FILE *fp = fopen(tmp, "wb");
    if (!fp) return;
    fprintf(fp, "peer=%s\nphase=%s\npct=%d\nlast=%s\n", peer, phase, pct, last ? last : "");
    fclose(fp);
    rename(tmp, dst);
}

static void load_pubkey(uint8_t pk[32]) {
    memcpy(pk, kOwnerPubKey, 32);
    FILE *fp = fopen(g_pubkey_file, "rb");
    if (!fp) return;
    char buf[160] = {0};
    size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
    fclose(fp);
    size_t s = 0;
    while (s < n && isspace((unsigned char)buf[s])) ++s;
    uint8_t cand[32];
    if (n - s >= 64 && decode_hex(buf + s, 64, cand, 32) == 0) memcpy(pk, cand, 32);
}

static int handle_log(int fd, const char *json) {
    char path[336];
    snprintf(path, sizeof(path), "%s/launch.log", g_root);
    uint64_t want = 65536, off = 0, has_off = 0;
    json_get_u64(json, "max", &want);
    if (json_get_u64(json, "offset", &off) == 0) has_off = 1;
    if (want == 0 || want > HKTP_MAX_FRAME_LEN) want = HKTP_MAX_FRAME_LEN;
    struct stat st;
    uint64_t size = (stat(path, &st) == 0) ? (uint64_t)st.st_size : 0;
    if (!has_off) off = size > want ? size - want : 0;
    if (off > size) off = size;
    uint64_t len = size - off < want ? size - off : want;
    static uint8_t buf[HKTP_MAX_FRAME_LEN];
    size_t got = 0;
    int lf = open(path, O_RDONLY);
    if (lf >= 0) {
        if (lseek(lf, (off_t)off, SEEK_SET) >= 0) {
            while (got < len) {
                ssize_t r = read(lf, buf + got, (size_t)(len - got));
                if (r <= 0) break;
                got += (size_t)r;
            }
        }
        close(lf);
    }
    if (send_rsp_json(fd, CMD_LOG, "{\"code\":\"1\",\"size\":%llu,\"offset\":%llu,\"len\":%zu}",
                      (unsigned long long)size, (unsigned long long)off, got) != 0) return -1;
    uint32_t rc = CMD_LOG | RSP_MASK;
    uint8_t hdr[10] = { HKTP_MAGIC, HKTP_CHAN_DATA, (uint8_t)(rc >> 24), (uint8_t)(rc >> 16),
                        (uint8_t)(rc >> 8), (uint8_t)rc, (uint8_t)(got >> 24), (uint8_t)(got >> 16),
                        (uint8_t)(got >> 8), (uint8_t)got };
    if (send_exact(fd, hdr, 10) != 0) return -1;
    return got ? send_exact(fd, buf, got) : 0;
}

static int handle_ctl(int fd, uint32_t cmd, const char *json) {
    char app_id[64] = {0};
    if (json_get_str(json, "appId", app_id, sizeof(app_id)) != 0 || !valid_app_id(app_id)) {
        return send_rsp_json(fd, cmd, "{\"code\":\"2\",\"msg\":\"invalid appId\"}");
    }
    char dir[320], tmp[352], dst[352];
    snprintf(dir, sizeof(dir), "%s/run", g_root);
    mkdir(dir, 0755);
    snprintf(tmp, sizeof(tmp), "%s/ctl.tmp", dir);
    snprintf(dst, sizeof(dst), "%s/ctl", dir);
    FILE *fp = fopen(tmp, "wb");
    if (!fp) return send_rsp_json(fd, cmd, "{\"code\":\"5\",\"msg\":\"ctl write failed\"}");
    fprintf(fp, "%s %s\n", cmd == CMD_LAUNCH ? "launch" : "stop", app_id);
    fclose(fp);
    rename(tmp, dst);
    ensure_shell_running(1);
    hkd_log("ctl %s %s queued", cmd == CMD_LAUNCH ? "launch" : "stop", app_id);
    return send_rsp_json(fd, cmd, "{\"code\":\"1\",\"queued\":true,\"appId\":\"%s\"}", app_id);
}

static int send_binary_frame(int fd, uint32_t cmd, const uint8_t *data, size_t len) {
    if (len > HKTP_MAX_FRAME_LEN) return -1;
    uint32_t rsp_cmd = cmd | RSP_MASK;
    uint8_t hdr[10] = {
        HKTP_MAGIC, HKTP_CHAN_DATA,
        (uint8_t)(rsp_cmd >> 24), (uint8_t)(rsp_cmd >> 16),
        (uint8_t)(rsp_cmd >> 8), (uint8_t)rsp_cmd,
        (uint8_t)(len >> 24), (uint8_t)(len >> 16),
        (uint8_t)(len >> 8), (uint8_t)len
    };
    if (send_exact(fd, hdr, sizeof(hdr)) != 0) return -1;
    return len > 0 ? send_exact(fd, data, len) : 0;
}

static int handle_file_get(int fd, const char *json) {
    char rel[HKD_MAX_REL_PATH + 1] = {0};
    uint64_t offset = 0, want = HKTP_MAX_FRAME_LEN;
    if (json_get_str(json, "path", rel, sizeof(rel)) != 0) {
        return send_rsp_json(fd, CMD_FILE_GET, "{\"code\":\"2\",\"msg\":\"missing path\"}");
    }
    if (json_get_u64(json, "offset", &offset) != 0) offset = 0;
    if (json_get_u64(json, "max", &want) != 0 || want == 0 || want > HKTP_MAX_FRAME_LEN) {
        want = HKTP_MAX_FRAME_LEN;
    }

    char full[640];
    if (resolve_file_path(rel, 0, full, sizeof(full)) != 0) {
        return send_rsp_json(fd, CMD_FILE_GET,
                             "{\"code\":\"2\",\"msg\":\"path invalid or unsafe\"}");
    }
    int hfd = open(full, O_RDONLY | O_NOFOLLOW);
    if (hfd < 0) {
        return send_rsp_json(fd, CMD_FILE_GET, "{\"code\":\"5\",\"msg\":\"file not found or unsafe\"}");
    }
    struct stat st;
    if (fstat(hfd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(hfd);
        return send_rsp_json(fd, CMD_FILE_GET, "{\"code\":\"5\",\"msg\":\"file not found\"}");
    }
    uint64_t size = (uint64_t)st.st_size;
    if (size > HKD_MAX_FILE_SIZE) {
        close(hfd);
        return send_rsp_json(fd, CMD_FILE_GET, "{\"code\":\"3\",\"msg\":\"file exceeds 8 MiB\"}");
    }
    if (offset > size) {
        close(hfd);
        return send_rsp_json(fd, CMD_FILE_GET, "{\"code\":\"6\",\"msg\":\"offset beyond EOF\"}");
    }
    uint64_t avail = size - offset;
    uint64_t len64 = avail < want ? avail : want;
    size_t len = (size_t)len64;

    size_t got = 0;
    if (lseek(hfd, (off_t)offset, SEEK_SET) >= 0) {
        while (got < len) {
            ssize_t r = read(hfd, g_tx_payload + got, len - got);
            if (r <= 0) {
                if (r < 0 && errno == EINTR) continue;
                break;
            }
            got += (size_t)r;
        }
    }
    close(hfd);

    if (send_rsp_json(fd, CMD_FILE_GET,
                      "{\"code\":\"1\",\"size\":%llu,\"offset\":%llu,\"len\":%zu}",
                      (unsigned long long)size, (unsigned long long)offset, got) != 0) return -1;
    return send_binary_frame(fd, CMD_FILE_GET, g_tx_payload, got);
}

static int handle_file_put_start(int fd, FileSession *s, const char *json) {
    if (s->active) return send_rsp_json(fd, CMD_FILE_PUT_START,
                                        "{\"code\":\"9\",\"msg\":\"file upload already active\"}");
    reset_file_upload(s);
    char rel[HKD_MAX_REL_PATH + 1] = {0};
    char sha_hex[128] = {0};
    uint64_t size = 0;
    if (json_get_str(json, "path", rel, sizeof(rel)) != 0 ||
        json_get_u64(json, "size", &size) != 0 || size == 0 || size > HKD_MAX_FILE_SIZE ||
        json_get_str(json, "sha256", sha_hex, sizeof(sha_hex)) != 0 ||
        strlen(sha_hex) != 64 || decode_hex(sha_hex, 64, s->expected_sha, 32) != 0) {
        return send_rsp_json(fd, CMD_FILE_PUT_START,
                             "{\"code\":\"2\",\"msg\":\"invalid path/size/sha256\"}");
    }
    if (resolve_file_path(rel, 1, s->final_path, sizeof(s->final_path)) != 0) {
        return send_rsp_json(fd, CMD_FILE_PUT_START,
                             "{\"code\":\"2\",\"msg\":\"path invalid or unsafe\"}");
    }
    uint64_t total = 0, used = 0, avail = 0;
    get_disk_stats(&total, &used, &avail);
    if (avail > 0 && avail < size + HKD_MIN_FREE_HEADROOM) {
        return send_rsp_json(fd, CMD_FILE_PUT_START,
                             "{\"code\":\"4\",\"msg\":\"insufficient userdata free space\"}");
    }

    char tmp_dir[320];
    snprintf(tmp_dir, sizeof(tmp_dir), "%s/tmp", g_root);
    mkdir(g_root, 0755);
    mkdir(tmp_dir, 0755);
    snprintf(s->part_path, sizeof(s->part_path), "%s/fp.part", tmp_dir);
    unlink(s->part_path);
    int flags = O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW;
    snprintf(s->rel_path, sizeof(s->rel_path), "%s", rel);
    s->out_fd = open(s->part_path, flags, 0644);
    if (s->out_fd < 0) {
        reset_file_upload(s);
        return send_rsp_json(fd, CMD_FILE_PUT_START, "{\"code\":\"5\",\"msg\":\"cannot open staging file\"}");
    }
    hk_sha256_init(&s->sha_ctx);
    s->expected_size = size;
    s->received_size = 0;
    s->active = 1;
    hkd_log("file put start path=%s size=%llu", rel, (unsigned long long)size);
    return send_rsp_json(fd, CMD_FILE_PUT_START, "{\"code\":\"1\",\"chunk\":%u}", HKTP_MAX_FRAME_LEN);
}

static int handle_file_data_chunk(FileSession *s, const uint8_t *data, uint32_t len) {
    if (!s->active || s->out_fd < 0) return -1;
    if (len == 0 || (uint64_t)len > s->expected_size - s->received_size) {
        reset_file_upload(s);
        return -1;
    }
    hk_sha256_update(&s->sha_ctx, data, len);
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(s->out_fd, data + off, len - off);
        if (w <= 0) {
            if (w < 0 && errno == EINTR) continue;
            reset_file_upload(s);
            return -1;
        }
        off += (size_t)w;
    }
    s->received_size += len;
    return 0;
}

static int handle_file_put_end(int fd, FileSession *s) {
    if (!s->active || s->out_fd < 0) {
        reset_file_upload(s);
        return send_rsp_json(fd, CMD_FILE_PUT_END, "{\"code\":\"2\",\"msg\":\"no file upload\"}");
    }
    if (s->received_size != s->expected_size) {
        uint64_t got = s->received_size, want = s->expected_size;
        reset_file_upload(s);
        return send_rsp_json(fd, CMD_FILE_PUT_END,
                             "{\"code\":\"6\",\"msg\":\"size mismatch\",\"received\":%llu,\"expected\":%llu}",
                             (unsigned long long)got, (unsigned long long)want);
    }
    uint8_t actual[32];
    hk_sha256_final(&s->sha_ctx, actual);
    fsync(s->out_fd);
    close(s->out_fd);
    s->out_fd = -1;
    uint8_t diff = 0;
    for (int i = 0; i < 32; ++i) diff |= actual[i] ^ s->expected_sha[i];
    if (diff != 0) {
        hkd_log("file sha256 mismatch path=%s", s->rel_path);
        reset_file_upload(s);
        return send_rsp_json(fd, CMD_FILE_PUT_END, "{\"code\":\"7\",\"msg\":\"sha256 mismatch\"}");
    }

    mode_t target_mode = 0644;
    struct stat st;
    if (lstat(s->final_path, &st) == 0) {
        if (S_ISLNK(st.st_mode)) {
            reset_file_upload(s);
            return send_rsp_json(fd, CMD_FILE_PUT_END, "{\"code\":\"2\",\"msg\":\"symlink target rejected\"}");
        }
        if (!S_ISREG(st.st_mode)) {
            reset_file_upload(s);
            return send_rsp_json(fd, CMD_FILE_PUT_END, "{\"code\":\"2\",\"msg\":\"target is not a regular file\"}");
        }
        target_mode = (mode_t)(st.st_mode & 0777);
    }
    if (chmod(s->part_path, target_mode) != 0) {
        reset_file_upload(s);
        return send_rsp_json(fd, CMD_FILE_PUT_END, "{\"code\":\"5\",\"msg\":\"chmod failed\"}");
    }
    if (rename(s->part_path, s->final_path) != 0) {
        reset_file_upload(s);
        return send_rsp_json(fd, CMD_FILE_PUT_END, "{\"code\":\"5\",\"msg\":\"rename failed\"}");
    }
    char path_copy[HKD_MAX_REL_PATH + 1];
    snprintf(path_copy, sizeof(path_copy), "%s", s->rel_path);
    reset_file_upload(s);
    return send_rsp_json(fd, CMD_FILE_PUT_END,
                         "{\"code\":\"1\",\"path\":\"%s\"}", path_copy);
}

static void serve_client(int cfd, const char *peer_ip) {
    struct timeval tv;
    tv.tv_sec = 25;
    tv.tv_usec = 0;
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    int one = 1;
    setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    UploadSession sess;
    memset(&sess, 0, sizeof(sess));
    sess.out_fd = -1;
    sess.auto_install = 1;
    FileSession fsess;
    memset(&fsess, 0, sizeof(fsess));
    fsess.out_fd = -1;

    uint8_t nonce[32];
    char nonce_hex[65];
    int authed = 0;
    {
        int ufd = open("/dev/urandom", O_RDONLY);
        size_t got = 0;
        while (ufd >= 0 && got < sizeof(nonce)) {
            ssize_t r = read(ufd, nonce + got, sizeof(nonce) - got);
            if (r <= 0) break;
            got += (size_t)r;
        }
        if (ufd >= 0) close(ufd);
        if (got != sizeof(nonce)) return;
        static const char *hx = "0123456789abcdef";
        for (int i = 0; i < 32; ++i) { nonce_hex[i * 2] = hx[nonce[i] >> 4]; nonce_hex[i * 2 + 1] = hx[nonce[i] & 15]; }
        nonce_hex[64] = '\0';
        if (send_rsp_json(cfd, CMD_HELLO, "{\"code\":\"1\",\"proto\":\"HKTP/1\",\"auth\":\"ed25519\",\"nonce\":\"%s\"}",
                          nonce_hex) != 0) return;
    }
    write_state(peer_ip, "connected", 0, "");

    for (;;) {
        drain_ctl_fifo();
        uint8_t hdr[10];
        if (recv_exact(cfd, hdr, sizeof(hdr)) != 0) break;

        if (hdr[0] != HKTP_MAGIC) {
            hkd_log("rejected non-HKTP magic 0x%02x from %s", hdr[0], peer_ip);
            break;
        }
        uint8_t chan = hdr[1];
        uint32_t cmd = ((uint32_t)hdr[2] << 24) | ((uint32_t)hdr[3] << 16) |
                       ((uint32_t)hdr[4] << 8)  | (uint32_t)hdr[5];
        uint32_t len = ((uint32_t)hdr[6] << 24) | ((uint32_t)hdr[7] << 16) |
                       ((uint32_t)hdr[8] << 8)  | (uint32_t)hdr[9];
        if (len > HKTP_MAX_FRAME_LEN) {
            hkd_log("rejected oversized frame len=%u from %s", len, peer_ip);
            break;
        }
        if (len > 0 && recv_exact(cfd, g_rx_payload, len) != 0) break;
        g_rx_payload[len] = '\0';

        int rc = 0;
        if (!authed && !(chan == HKTP_CHAN_CTRL && (cmd == CMD_AUTH || cmd == CMD_STATUS || cmd == CMD_HEARTBEAT))) {
            hkd_log("rejected unauthenticated cmd 0x%08x from %s", cmd, peer_ip);
            send_rsp_json(cfd, cmd, "{\"code\":\"10\",\"msg\":\"authentication required\"}");
            break;
        }
        if (chan == HKTP_CHAN_CTRL && cmd == CMD_AUTH) {
            char msg[96];
            int mlen = snprintf(msg, sizeof(msg), "HKTP1-AUTH:%s", nonce_hex);
            uint8_t pk[32];
            load_pubkey(pk);
            if (len == 64 && hk_ed25519_verify(g_rx_payload, (const uint8_t *)msg, (size_t)mlen, pk) == 0) {
                authed = 1;
                hkd_log("auth ok peer=%s", peer_ip);
                rc = send_rsp_json(cfd, CMD_AUTH, "{\"code\":\"1\"}");
            } else {
                hkd_log("auth FAILED peer=%s", peer_ip);
                send_rsp_json(cfd, CMD_AUTH, "{\"code\":\"10\",\"msg\":\"bad signature\"}");
                break;
            }
        } else if (chan == HKTP_CHAN_DATA && cmd == CMD_DATA) {
            if (fsess.active) {
                rc = handle_file_data_chunk(&fsess, g_rx_payload, len);
                if (rc == 0 && fsess.expected_size) {
                    int pct = (int)(fsess.received_size * 100 / fsess.expected_size);
                    static int last_file_pct = -1;
                    if (pct / 10 != last_file_pct / 10) {
                        write_state(peer_ip, "receiving-file", pct, fsess.rel_path);
                        last_file_pct = pct;
                    }
                }
            } else {
                rc = handle_data_chunk(&sess, g_rx_payload, len);
                if (rc == 0 && sess.expected_size) {
                    int pct = (int)(sess.received_size * 100 / sess.expected_size);
                    static int last_pct = -1;
                    if (pct / 10 != last_pct / 10) { write_state(peer_ip, "receiving", pct, sess.filename); last_pct = pct; }
                }
            }
        } else if (chan == HKTP_CHAN_DATA && cmd == CMD_PROGRESS) {
            rc = 0;
        } else if (chan == HKTP_CHAN_CTRL) {
            if (cmd == CMD_RESET) {
                reset_upload(&sess);
                reset_file_upload(&fsess);
                rc = send_rsp_json(cfd, CMD_RESET, "{\"code\":\"1\"}");
            } else if (cmd == CMD_STATUS) {
                if (authed) {
                    rc = handle_status(cfd);
                } else {
                    rc = send_rsp_json(cfd, CMD_STATUS, "{\"code\":\"1\",\"protocol\":\"HKTP/1\",\"version\":\"1.2\",\"port\":%d,\"authed\":false}", g_port);
                }
            } else if (cmd == CMD_LOG) {
                rc = handle_log(cfd, (const char *)g_rx_payload);
            } else if (cmd == CMD_LOGCLEAR) {
                char p1[336], p2[336];
                snprintf(p1, sizeof(p1), "%s/launch.log", g_root);
                snprintf(p2, sizeof(p2), "%s/launch.log.1", g_root);
                unlink(p1); unlink(p2);
                rc = send_rsp_json(cfd, CMD_LOGCLEAR, "{\"code\":\"1\"}");
            } else if (cmd == CMD_LAUNCH || cmd == CMD_STOP) {
                rc = handle_ctl(cfd, cmd, (const char *)g_rx_payload);
            } else if (cmd == CMD_START) {
                if (fsess.active) {
                    rc = send_rsp_json(cfd, CMD_START, "{\"code\":\"9\",\"msg\":\"file upload session active\"}");
                } else {
                    rc = handle_start(cfd, &sess, (const char *)g_rx_payload);
                }
            } else if (cmd == CMD_PREPARE) {
                rc = handle_prepare(cfd, &sess);
            } else if (cmd == CMD_END) {
                char fn[128];
                snprintf(fn, sizeof(fn), "%s", sess.filename);
                rc = handle_end(cfd, &sess);
                write_state(peer_ip, "connected", 100, fn);
            } else if (cmd == CMD_UNINSTALL) {
                rc = handle_uninstall(cfd, (const char *)g_rx_payload);
            } else if (cmd == CMD_FILE_GET) {
                rc = handle_file_get(cfd, (const char *)g_rx_payload);
            } else if (cmd == CMD_FILE_LIST) {
                rc = handle_file_list(cfd, (const char *)g_rx_payload);
            } else if (cmd == CMD_FILE_MKDIR) {
                rc = handle_file_mkdir(cfd, (const char *)g_rx_payload);
            } else if (cmd == CMD_FILE_DELETE) {
                rc = handle_file_delete(cfd, (const char *)g_rx_payload);
            } else if (cmd == CMD_FILE_PUT_START) {
                if (sess.active) {
                    rc = send_rsp_json(cfd, CMD_FILE_PUT_START, "{\"code\":\"9\",\"msg\":\"HKP upload session active\"}");
                } else {
                    rc = handle_file_put_start(cfd, &fsess, (const char *)g_rx_payload);
                }
            } else if (cmd == CMD_FILE_PUT_END) {
                char path_copy[HKD_MAX_REL_PATH + 1];
                snprintf(path_copy, sizeof(path_copy), "%s", fsess.rel_path);
                rc = handle_file_put_end(cfd, &fsess);
                write_state(peer_ip, "connected", 100, path_copy);
            } else if (cmd == CMD_HEARTBEAT) {
                rc = 0;
            } else {
                rc = send_rsp_json(cfd, cmd, "{\"code\":\"9\",\"msg\":\"unknown cmd\"}");
            }
        } else {
            break;
        }
        if (rc != 0) break;
    }

    reset_upload(&sess);
    reset_file_upload(&fsess);
    write_state("", "idle", 0, "");
}

int main(int argc, char **argv) {
    /* Multi-call subcommand dispatch (keeps 3-file runtime whitelist compatible
     * with on-vehicle hk-install >= 0.6.2 while zero-Qt for daemon mode). */
    const char *prog = (argc > 0 && argv[0]) ? strrchr(argv[0], '/') : NULL;
    prog = prog ? (prog + 1) : ((argc > 0 && argv[0]) ? argv[0] : "hkd");
    if (strcmp(prog, "hk-theme") == 0) {
        return hk_theme_main(argc, argv);
    }
    if (strcmp(prog, "hk-anim-apply") == 0) {
        return hk_anim_main(argc, argv);
    }
    if (argc >= 2) {
        if (strcmp(argv[1], "--theme") == 0) {
            return hk_theme_main(argc, argv);
        }
        if (strcmp(argv[1], "--anim-apply") == 0 || strcmp(argv[1], "--anim-restore") == 0 ||
            strcmp(argv[1], "--shutdown-apply") == 0 || strcmp(argv[1], "--shutdown-restore") == 0 ||
            strcmp(argv[1], "--wallpaper-apply") == 0 || strcmp(argv[1], "--wallpaper-restore") == 0) {
            return hk_anim_main(argc, argv);
        }
    }

    const char *bind_ip = "0.0.0.0";
    g_argv = argv;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            g_port = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--bind") == 0 && i + 1 < argc) {
            bind_ip = argv[++i];
        } else if (strcmp(argv[i], "--root") == 0 && i + 1 < argc) {
            snprintf(g_root, sizeof(g_root), "%s", argv[++i]);
            size_t rlen = strlen(g_root);
            while (rlen > 1 && g_root[rlen - 1] == '/') g_root[--rlen] = '\0';
        } else if (strcmp(argv[i], "--pubkey-file") == 0 && i + 1 < argc) {
            snprintf(g_pubkey_file, sizeof(g_pubkey_file), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--installer") == 0 && i + 1 < argc) {
            snprintf(g_installer_override, sizeof(g_installer_override), "%s", argv[++i]);
        }
    }

    if (g_port <= 0 || g_port == 22 || g_port == 5555 || g_port == 10086 || g_port == 10950 || g_port > 65535) {
        fprintf(stderr, "hkd: forbidden port %d (must avoid SSH 22, ADB 5555, OTA 10086/10950)\n", g_port);
        return 2;
    }

    signal(SIGPIPE, SIG_IGN);
    setup_ctl_fifo();

    int sfd = socket(AF_INET, SOCK_STREAM, 0);
    if (sfd < 0) {
        perror("socket");
        return 1;
    }
    g_sfd = sfd;
    int yes = 1;
    fcntl(sfd, F_SETFD, FD_CLOEXEC);
    setsockopt(sfd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)g_port);
    if (inet_pton(AF_INET, bind_ip, &addr.sin_addr) != 1) {
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
    }

    if (bind(sfd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        hkd_log("bind %s:%d failed errno=%d", bind_ip, g_port, errno);
        close(sfd);
        return 1;
    }
    if (listen(sfd, 4) != 0) {
        hkd_log("listen failed errno=%d", errno);
        close(sfd);
        return 1;
    }

    hkd_log("listening on %s:%d protocol=HKTP/1 root=%s ctl_fifo=%d",
            bind_ip, g_port, g_root, g_ctl_fd);

    /* Launch active non-stock theme first so rendering overlaps with mount restoration. */
    ensure_theme_running(0);
    (void)hk_anim_restore_boot_mounts(g_root);

    struct timespec boot_ts;
    clock_gettime(CLOCK_MONOTONIC, &boot_ts);
    int prewarm_done = 0;

    for (;;) {
        reap_children();
        if (g_theme_respawn_at_ms != 0 && hk_monotonic_ms() >= g_theme_respawn_at_ms) {
            g_theme_respawn_at_ms = 0;
            ensure_theme_running(1);
        }
        if (!prewarm_done) {
            struct timespec now_ts;
            clock_gettime(CLOCK_MONOTONIC, &now_ts);
            if (now_ts.tv_sec - boot_ts.tv_sec >= 8) {
                prewarm_done = 1; /* once, after the vehicle power-on peak */
                if (read_shell_pid() < 0) {
                    g_prewarm_next = 1;
                    ensure_shell_running(0);
                    hkd_log("idle prewarm hk-shell");
                }
            }
        }
        struct pollfd pfds[2];
        int nfds = 0;
        pfds[nfds].fd = sfd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;
        if (g_ctl_fd >= 0) {
            pfds[nfds].fd = g_ctl_fd;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }

        int pr = poll(pfds, (nfds_t)nfds, 1000);
        if (pr < 0) {
            if (errno == EINTR) continue;
            struct timespec ts = { 0, 100000000L };
            nanosleep(&ts, NULL);
            continue;
        }
        if (nfds == 2 && (pfds[1].revents & POLLIN)) {
            drain_ctl_fifo();
        }
        if (!(pfds[0].revents & POLLIN)) continue;

        struct sockaddr_in peer;
        socklen_t plen = sizeof(peer);
        int cfd = accept(sfd, (struct sockaddr *)&peer, &plen);
        if (cfd < 0) continue;
        fcntl(cfd, F_SETFD, FD_CLOEXEC);

        char ip[64] = "unknown";
        inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof(ip));
        uint32_t host_ip = ntohl(peer.sin_addr.s_addr);
        if (!is_allowed_p2p_peer(host_ip)) {
            hkd_log("rejected non-local peer %s", ip);
            close(cfd);
            continue;
        }
        serve_client(cfd, ip);
        close(cfd);
    }
}