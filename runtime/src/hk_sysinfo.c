/* hk-sysinfo — sample HAP diagnostic application for AE5i / HaruKaze.
 * Captures kernel version, uptime, memory summary and mounted filesystems
 * into /media/flash/userdata/harukaze/sysinfo-report.txt and exits 0.
 */
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static void copy_head(FILE *out, const char *label, const char *path, int max_lines)
{
    fprintf(out, "=== %s (%s) ===\n", label, path);
    FILE *in = fopen(path, "r");
    if (!in) {
        fprintf(out, "(unavailable)\n\n");
        return;
    }
    char line[256];
    int n = 0;
    while (n < max_lines && fgets(line, sizeof(line), in)) {
        fputs(line, out);
        ++n;
    }
    fclose(in);
    fputc('\n', out);
}

int main(void)
{
    const char *report = "/media/flash/userdata/harukaze/sysinfo-report.txt";
    FILE *out = fopen(report, "w");
    if (!out) return 1;

    fprintf(out, "HaruKaze HAP Diagnostic Report (hk-sysinfo 1.0.0)\n");
    fprintf(out, "pid=%d timestamp=%ld\n\n", (int)getpid(), (long)time(NULL));
    copy_head(out, "Kernel", "/proc/version", 2);
    copy_head(out, "Uptime", "/proc/uptime", 2);
    copy_head(out, "Memory", "/proc/meminfo", 6);
    copy_head(out, "Mounts", "/proc/mounts", 16);
    fflush(out);
    fsync(fileno(out));
    fclose(out);

    /* Read back report from YAFFS2 userdata and emit verification line to /dev/console */
    FILE *chk = fopen(report, "r");
    if (!chk) return 2;
    char buf[2048];
    size_t got = fread(buf, 1, sizeof(buf) - 1, chk);
    fclose(chk);
    buf[got] = '\0';
    int k_ok = (strstr(buf, "Linux version 4.9.217") != NULL) ? 1 : 0;
    int m_ok = (strstr(buf, "MemTotal:") != NULL) ? 1 : 0;
    FILE *con = fopen("/dev/console", "w");
    if (con) {
        fprintf(con, "[HKSYS] report=%s bytes=%zu kernel_ok=%d mem_ok=%d\n",
                report, got, k_ok, m_ok);
        fclose(con);
    }
    return (got > 100 && k_ok && m_ok) ? 0 : 3;
}
