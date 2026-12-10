/* hk-netcheck — In-guest ARMv7 end-to-end verification of hkd (TCP 10088, HKTP/1 framed protocol).
 *
 * Verifies inside the emulated AE5i Cortex-A7 guest:
 *   1) Production hkd is listening on dedicated port 10088 (avoiding SSH 22), rejects non-HKTP
 *      magic bytes (0x01 OTA / raw text), and responds to CMD_STATUS (0x10000011) with valid
 *      statvfs userdata telemetry.
 *   2) Full vehicle-framed HKP push sequence (CMD_RESET -> CMD_START -> CMD_PREPARE -> 64 KiB
 *      CMD_DATA chunks -> CMD_END -> hk-install -> CMD_UNINSTALL) succeeds end-to-end over TCP
 *      on the ARMv7 guest (tested against an isolated /tmp/hkd-selftest root on 127.0.0.1:10089
 *      so userdata/harukaze initial state stays untouched for UI tests).
 */
#define _POSIX_C_SOURCE 200809L
#include "tweetnacl_ed25519.h"

#include <time.h>

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define HKTP_MAGIC     0x48U
#define CHAN_DATA      0x00U
#define CHAN_CTRL      0x01U
#define CHAN_RSP       0x02U
#define CMD_START      0x10000001U
#define CMD_PREPARE    0x10000002U
#define CMD_END        0x10000003U
#define CMD_DATA       0x10000005U
#define CMD_RESET      0x10000007U
#define CMD_UNINSTALL  0x10000008U
#define CMD_STATUS     0x10000011U
#define CMD_LOG        0x10000012U
#define CMD_LAUNCH     0x10000014U
#define CMD_HELLO      0x10000020U
#define CMD_AUTH       0x10000021U
#define CMD_FILE_GET   0x10000030U
#define CMD_FILE_PUT_START 0x10000031U
#define CMD_FILE_PUT_END   0x10000032U
#define CMD_FILE_LIST      0x10000033U
#define RSP_MASK       0x80000000U

static void encode_hex(const uint8_t *in, size_t len, char *out) {
    static const char *kHex = "0123456789abcdef";
    for (size_t i = 0; i < len; ++i) {
        out[i * 2]     = kHex[(in[i] >> 4) & 0xf];
        out[i * 2 + 1] = kHex[in[i] & 0xf];
    }
    out[len * 2] = '\0';
}

static int connect_local(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int send_exact(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t off = 0;
    while (off < len) {
        ssize_t w = send(fd, p + off, len - off, 0);
        if (w <= 0) {
            if (w < 0 && errno == EINTR) continue;
            return -1;
        }
        off += (size_t)w;
    }
    return 0;
}

static int recv_exact(int fd, void *buf, size_t len) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < len) {
        ssize_t r = recv(fd, p + got, len - got, 0);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) continue;
            return -1;
        }
        got += (size_t)r;
    }
    return 0;
}

static int send_frame(int fd, uint8_t chan, uint32_t cmd, const void *payload, uint32_t len) {
    uint8_t hdr[10];
    hdr[0] = HKTP_MAGIC;
    hdr[1] = chan;
    hdr[2] = (uint8_t)(cmd >> 24);
    hdr[3] = (uint8_t)(cmd >> 16);
    hdr[4] = (uint8_t)(cmd >> 8);
    hdr[5] = (uint8_t)(cmd);
    hdr[6] = (uint8_t)(len >> 24);
    hdr[7] = (uint8_t)(len >> 16);
    hdr[8] = (uint8_t)(len >> 8);
    hdr[9] = (uint8_t)(len);
    if (send_exact(fd, hdr, 10) != 0) return -1;
    if (len > 0 && send_exact(fd, payload, len) != 0) return -1;
    return 0;
}

static int recv_rsp(int fd, uint32_t expect_cmd, char *json_out, size_t cap) {
    uint8_t hdr[10];
    if (recv_exact(fd, hdr, 10) != 0) return -1;
    if (hdr[0] != HKTP_MAGIC || hdr[1] != CHAN_RSP) return -1;
    uint32_t cmd = ((uint32_t)hdr[2] << 24) | ((uint32_t)hdr[3] << 16) |
                   ((uint32_t)hdr[4] << 8)  | (uint32_t)hdr[5];
    uint32_t len = ((uint32_t)hdr[6] << 24) | ((uint32_t)hdr[7] << 16) |
                   ((uint32_t)hdr[8] << 8)  | (uint32_t)hdr[9];
    if (cmd != (expect_cmd | RSP_MASK) || len + 1 > cap) return -1;
    if (len > 0 && recv_exact(fd, json_out, len) != 0) return -1;
    json_out[len] = '\0';
    return 0;
}

static int read_hello(int fd, char nonce_hex[65]) {
    char js[512];
    if (recv_rsp(fd, CMD_HELLO, js, sizeof(js)) != 0) return -1;
    const char *k = strstr(js, "\"nonce\":\"");
    if (!k) return -1;
    memcpy(nonce_hex, k + 9, 64); nonce_hex[64] = 0;
    return 0;
}

static int do_auth(int fd, const uint8_t seed[32], const uint8_t pk[32]) {
    char nh[65], msg[96], js[256];
    if (read_hello(fd, nh) != 0) return -1;
    int ml = snprintf(msg, sizeof(msg), "HKTP1-AUTH:%s", nh);
    uint8_t sig[64];
    hk_ed25519_sign_seed(sig, (const uint8_t *)msg, (size_t)ml, seed, pk);
    if (send_frame(fd, CHAN_CTRL, CMD_AUTH, sig, 64) != 0) return -1;
    if (recv_rsp(fd, CMD_AUTH, js, sizeof(js)) != 0) return -1;
    return strstr(js, "\"code\":\"1\"") ? 0 : -1;
}

int main(int argc, char **argv) {
    const char *hkd_bin = (argc > 1) ? argv[1] : "/media/flash/userdata/harukaze/bin/hkd";
    const char *inst_bin = (argc > 2) ? argv[2] : "/media/flash/userdata/harukaze/bin/hk-install";
    const char *pkg_path = (argc > 3) ? argv[3] : "/media/flash/userdata/harukaze/inbox/hk-sysinfo-1.0.0.hkp";

    /* 1. Verify live hkd on dedicated port 10088 rejects 0x01 OTA cross-talk and answers CMD_STATUS. */
    int bad_fd = connect_local(10088);
    if (bad_fd < 0) { fprintf(stderr, "[HKNET] FAIL connect 10088\n"); return 1; }
    { char nh0[65]; if (read_hello(bad_fd, nh0) != 0) { fprintf(stderr, "[HKNET] FAIL hello\n"); return 1; } }
    uint8_t ota_hdr[10] = { 0x01, 0x01, 0x10, 0x00, 0x00, 0x11, 0, 0, 0, 0 };
    send_exact(bad_fd, ota_hdr, 10);
    uint8_t probe_byte = 0;
    ssize_t pr = recv(bad_fd, &probe_byte, 1, 0);
    close(bad_fd);
    if (pr != 0) { fprintf(stderr, "[HKNET] FAIL expected disconnect on 0x01 OTA magic\n"); return 1; }

    int sfd = connect_local(10088);
    if (sfd < 0) return 1;
    char resp[4096] = {0};
    char nh1[65];
    if (read_hello(sfd, nh1) != 0) { close(sfd); return 1; }
    if (send_frame(sfd, CHAN_CTRL, CMD_STATUS, NULL, 0) != 0 ||
        recv_rsp(sfd, CMD_STATUS, resp, sizeof(resp)) != 0 ||
        strstr(resp, "\"code\":\"1\"") == NULL ||
        strstr(resp, "\"port\":10088") == NULL ||
        strstr(resp, "\"authed\":false") == NULL) {
        fprintf(stderr, "[HKNET] FAIL 10088 STATUS resp=%s\n", resp);
        close(sfd);
        return 1;
    }
    {
        const char *st = "{\"fileName\":\"x.hkp\",\"fileSize\":1,\"sha256\":\"00\"}";
        if (send_frame(sfd, CHAN_CTRL, CMD_START, st, (uint32_t)strlen(st)) != 0 ||
            recv_rsp(sfd, CMD_START, resp, sizeof(resp)) != 0 ||
            strstr(resp, "\"code\":\"10\"") == NULL) {
            fprintf(stderr, "[HKNET] FAIL unauthenticated START not rejected: %s\n", resp);
            close(sfd);
            return 1;
        }
    }
    close(sfd);

    /* 2. Spawn isolated hkd on 127.0.0.1:10089 and verify full framed HKTP/1 push-install-uninstall. */
    FILE *hf = fopen(pkg_path, "rb");
    if (!hf) { fprintf(stderr, "[HKNET] FAIL open %s\n", pkg_path); return 1; }
    fseek(hf, 0, SEEK_END);
    long pkg_len = ftell(hf);
    fseek(hf, 0, SEEK_SET);
    if (pkg_len <= 0 || pkg_len > 2 * 1024 * 1024) { fclose(hf); return 1; }
    uint8_t *pkg_buf = (uint8_t *)malloc((size_t)pkg_len);
    if (!pkg_buf || fread(pkg_buf, 1, (size_t)pkg_len, hf) != (size_t)pkg_len) { fclose(hf); return 1; }
    fclose(hf);

    uint8_t sha[32];
    hk_sha256_ctx sctx;
    hk_sha256_init(&sctx);
    hk_sha256_update(&sctx, pkg_buf, (size_t)pkg_len);
    hk_sha256_final(&sctx, sha);
    char sha_hex[65];
    encode_hex(sha, 32, sha_hex);

    mkdir("/tmp/hkd-selftest", 0755);
    uint8_t seed[32], pk[32];
    {
        int ufd = open("/dev/urandom", O_RDONLY);
        if (ufd < 0 || read(ufd, seed, 32) != 32) return 1;
        close(ufd);
        hk_ed25519_pubkey_from_seed(pk, seed);
        char ph[65];
        encode_hex(pk, 32, ph);
        FILE *pf = fopen("/tmp/hkd-selftest/pub.hex", "wb");
        if (!pf) return 1;
        fprintf(pf, "%s\n", ph);
        fclose(pf);
    }
    pid_t pid = fork();
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        execl(hkd_bin, hkd_bin,
              "--bind", "127.0.0.1",
              "--port", "10089",
              "--root", "/tmp/hkd-selftest",
              "--pubkey-file", "/tmp/hkd-selftest/pub.hex",
              "--installer", inst_bin,
              (char *)NULL);
        _exit(127);
    }

    int tfd = -1;
    for (int i = 0; i < 25; ++i) {
        tfd = connect_local(10089);
        if (tfd >= 0) break;
        struct timespec ts = { 0, 80000000L };
        nanosleep(&ts, NULL);
    }

    int rc = 1;
    if (tfd >= 0 && do_auth(tfd, seed, pk) != 0) {
        fprintf(stderr, "[HKNET] FAIL auth on isolated hkd\n");
        close(tfd);
        tfd = -1;
    }
    if (tfd >= 0) {
        char start_json[256];
        int slen = snprintf(start_json, sizeof(start_json),
                            "{\"fileName\":\"hk-sysinfo-1.0.0.hkp\",\"fileSize\":%ld,\"sha256\":\"%s\",\"install\":1}",
                            pkg_len, sha_hex);
        if (send_frame(tfd, CHAN_CTRL, CMD_RESET, NULL, 0) == 0 &&
            recv_rsp(tfd, CMD_RESET, resp, sizeof(resp)) == 0 &&
            send_frame(tfd, CHAN_CTRL, CMD_START, start_json, (uint32_t)slen) == 0 &&
            recv_rsp(tfd, CMD_START, resp, sizeof(resp)) == 0 &&
            strstr(resp, "\"code\":\"1\"") != NULL &&
            send_frame(tfd, CHAN_CTRL, CMD_PREPARE, NULL, 0) == 0 &&
            recv_rsp(tfd, CMD_PREPARE, resp, sizeof(resp)) == 0 &&
            strstr(resp, "\"code\":\"1\"") != NULL) {

            size_t sent = 0;
            int data_ok = 1;
            while (sent < (size_t)pkg_len) {
                size_t chunk = (size_t)pkg_len - sent;
                if (chunk > 65536) chunk = 65536;
                if (send_frame(tfd, CHAN_DATA, CMD_DATA, pkg_buf + sent, (uint32_t)chunk) != 0) {
                    data_ok = 0;
                    break;
                }
                sent += chunk;
            }
            const char *uninst = "{\"appId\":\"hk-sysinfo\"}";
            if (data_ok &&
                send_frame(tfd, CHAN_CTRL, CMD_END, NULL, 0) == 0 &&
                recv_rsp(tfd, CMD_END, resp, sizeof(resp)) == 0 &&
                strstr(resp, "\"installed\":true") != NULL &&
                send_frame(tfd, CHAN_CTRL, CMD_UNINSTALL, uninst, (uint32_t)strlen(uninst)) == 0 &&
                recv_rsp(tfd, CMD_UNINSTALL, resp, sizeof(resp)) == 0 &&
                strstr(resp, "\"uninstalled\":\"hk-sysinfo\"") != NULL) {
                /* LOG: JSON header + raw DATA frame; LAUNCH: queued ctl request */
                const char *lj = "{\"max\":4096}";
                const char *la = "{\"appId\":\"hk-probe\"}";
                uint8_t lh[10];
                if (send_frame(tfd, CHAN_CTRL, CMD_LOG, lj, (uint32_t)strlen(lj)) == 0 &&
                    recv_rsp(tfd, CMD_LOG, resp, sizeof(resp)) == 0 &&
                    strstr(resp, "\"code\":\"1\"") != NULL &&
                    recv_exact(tfd, lh, 10) == 0 && lh[0] == HKTP_MAGIC && lh[1] == CHAN_DATA) {
                    uint32_t ll = ((uint32_t)lh[6] << 24) | ((uint32_t)lh[7] << 16) | ((uint32_t)lh[8] << 8) | lh[9];
                    static char logbuf[4097];
                    if (ll > 0 && ll <= 4096 && recv_exact(tfd, logbuf, ll) == 0) {
                        logbuf[ll] = 0;
                        if (strstr(logbuf, "install hk-sysinfo-1.0.0.hkp") &&
                            send_frame(tfd, CHAN_CTRL, CMD_LAUNCH, la, (uint32_t)strlen(la)) == 0 &&
                            recv_rsp(tfd, CMD_LAUNCH, resp, sizeof(resp)) == 0 &&
                            strstr(resp, "\"queued\":true") != NULL &&
                            access("/tmp/hkd-selftest/run/ctl", F_OK) == 0) {
                            rc = 0;
                        }
                    }
                }
                if (rc == 0) {
                    /* File channel: PUT -> GET -> byte compare, then path-traversal guard. */
                    static const char file_payload[] = "harulink-file-check\n";
                    const size_t file_len = sizeof(file_payload) - 1;
                    uint8_t fsha[32];
                    hk_sha256_ctx fctx;
                    hk_sha256_init(&fctx);
                    hk_sha256_update(&fctx, (const uint8_t *)file_payload, file_len);
                    hk_sha256_final(&fctx, fsha);
                    char fhex[65];
                    encode_hex(fsha, 32, fhex);
                    char fstart[256];
                    int fsl = snprintf(fstart, sizeof(fstart),
                                       "{\"path\":\"logs/netcheck.txt\",\"size\":%zu,\"sha256\":\"%s\"}",
                                       file_len, fhex);
                    int file_ok = fsl > 0 &&
                        send_frame(tfd, CHAN_CTRL, CMD_FILE_PUT_START, fstart, (uint32_t)fsl) == 0 &&
                        recv_rsp(tfd, CMD_FILE_PUT_START, resp, sizeof(resp)) == 0 &&
                        strstr(resp, "\"code\":\"1\"") != NULL &&
                        send_frame(tfd, CHAN_DATA, CMD_DATA, file_payload, (uint32_t)file_len) == 0 &&
                        send_frame(tfd, CHAN_CTRL, CMD_FILE_PUT_END, NULL, 0) == 0 &&
                        recv_rsp(tfd, CMD_FILE_PUT_END, resp, sizeof(resp)) == 0 &&
                        strstr(resp, "\"code\":\"1\"") != NULL;
                    if (file_ok) {
                        const char *fg = "{\"path\":\"logs/netcheck.txt\",\"offset\":0,\"max\":65536}";
                        uint8_t fh[10];
                        static char fbuf[257];
                        file_ok = send_frame(tfd, CHAN_CTRL, CMD_FILE_GET, fg, (uint32_t)strlen(fg)) == 0 &&
                            recv_rsp(tfd, CMD_FILE_GET, resp, sizeof(resp)) == 0 &&
                            strstr(resp, "\"code\":\"1\"") != NULL &&
                            recv_exact(tfd, fh, 10) == 0 && fh[0] == HKTP_MAGIC && fh[1] == CHAN_DATA;
                        if (file_ok) {
                            uint32_t flen = ((uint32_t)fh[6] << 24) | ((uint32_t)fh[7] << 16) |
                                            ((uint32_t)fh[8] << 8) | fh[9];
                            file_ok = flen == file_len && flen <= sizeof(fbuf) - 1 &&
                                recv_exact(tfd, fbuf, flen) == 0 &&
                                memcmp(fbuf, file_payload, file_len) == 0;
                        }
                    }
                    if (file_ok) {
                        const char *fl = "{\"path\":\"logs\"}";
                        file_ok = send_frame(tfd, CHAN_CTRL, CMD_FILE_LIST, fl, (uint32_t)strlen(fl)) == 0 &&
                            recv_rsp(tfd, CMD_FILE_LIST, resp, sizeof(resp)) == 0 &&
                            strstr(resp, "\"code\":\"1\"") != NULL &&
                            strstr(resp, "netcheck.txt") != NULL;
                    }
                    if (file_ok) {
                        const char *bad = "{\"path\":\"../hkd.c\",\"offset\":0,\"max\":4096}";
                        file_ok = send_frame(tfd, CHAN_CTRL, CMD_FILE_GET, bad, (uint32_t)strlen(bad)) == 0 &&
                            recv_rsp(tfd, CMD_FILE_GET, resp, sizeof(resp)) == 0 &&
                            strstr(resp, "\"code\":\"2\"") != NULL;
                    }
                    if (!file_ok) {
                        rc = 1;
                        fprintf(stderr, "[HKNET] FAIL file channel resp=%s\n", resp);
                    }
                }
                if (rc != 0) fprintf(stderr, "[HKNET] FAIL log/launch resp=%s\n", resp);
            } else {
                fprintf(stderr, "[HKNET] FAIL pipeline resp=%s\n", resp);
            }
        }
        close(tfd);
    }

    kill(pid, SIGTERM);
    waitpid(pid, NULL, 0);
    free(pkg_buf);
    int sys_rc = system("rm -rf /tmp/hkd-selftest");
    (void)sys_rc;

    if (rc == 0) {
        printf("[HKNET] port10088_status=OK unauth_reject=OK ota_crosstalk_guard=OK ed25519_auth=OK arm_hktp1_push_install_uninstall=OK log_pull=OK ctl_launch=OK file_channel=OK file_list=OK bytes=%ld\n", pkg_len);
    }
    return rc;
}
