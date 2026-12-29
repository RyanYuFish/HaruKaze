#ifndef HK_ANIM_APPLY_HPP
#define HK_ANIM_APPLY_HPP

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Multi-call entry points invoked by `hkd --anim-apply`, `--anim-restore`,
 * `--shutdown-apply`, `--shutdown-restore`, `--wallpaper-apply`, `--wallpaper-restore`,
 * or argv[0]="hk-anim-apply". */
int hk_anim_main(int argc, char **argv);

/* Boot-time helper called by hkd daemon startup to re-apply persisted
 * shutdown.h264 bind-mount if `<root>/active/shutdown.h264` exists. */
int hk_anim_restore_boot_mounts(const char *root_dir);

/* Validate a boot.mkv or shutdown.h264 file offline (no MTD/mount side effects). */
int hk_anim_validate_boot_mkv(const char *path, char *err_buf, size_t err_cap);
int hk_anim_validate_shutdown_h264(const char *path, char *err_buf, size_t err_cap);

/* Build the canonical 48-byte AE5i/AE7 PART container header for a boot.mkv of video_size bytes.
 * Returns 0 on success, non-zero if video_size is 0 or exceeds 56272 B. */
int hk_anim_build_part_header(uint32_t video_size, uint8_t out_hdr48[48]);

#ifdef __cplusplus
}
#endif

#endif /* HK_ANIM_APPLY_HPP */
