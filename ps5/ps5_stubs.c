// OdysseyPS5: clean stubs for desktop-only features excluded from the PS5 build
// (Discord Rich Presence, GitHub auto-updater, SMOO/PT-BR network installers,
//  PC runtime gamebuilder, Switch 2 BLE transport, XInput fallback, DSU server,
//  Action Guide local HTTP server, and NVIDIA DLSS probe).
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "discord.h"
#include "updater.h"
#include "smoo_install.h"
#include "ptbr_install.h"
#include "gamebuild.h"
#include "switch2.h"
#include "xinput_fallback.h"
#include "hle/dsu.h"
#include "hle/manual_http.h"
#include "nvn/vulkan/dlss_probe.h"

// ---- discord.h
void discord_start(void) {}
void discord_set_stage(const char *stage) { (void)stage; }
const char *discord_kingdom_of(const char *stage) { (void)stage; return NULL; }

// ---- updater.h
void updater_startup(void) {}
void updater_auto_check(void) {}
void updater_check(void) {}
void updater_install(void) {}
void updater_restart(void) {}
void updater_status(UpdStatus *out) {
    if (!out) return;
    memset(out, 0, sizeof *out);
    out->state = UPD_UNCONFIGURED;
}
const char *updater_repo(void) { return ""; }

// ---- smoo_install.h
void smoo_install_status(SmooInstallStatus *out) {
    if (!out) return;
    memset(out, 0, sizeof *out);
    out->state = SMOO_INSTALL_IDLE;
}
bool smoo_install_busy(void) { return false; }
bool smoo_install_installed(const char *data_root) { (void)data_root; return false; }
bool smoo_install_wanted(bool online, bool installed, bool own_code_mod) {
    (void)online; (void)installed; (void)own_code_mod; return false;
}
bool smoo_install_boot(void) { return false; }
bool smoo_install_auto(const char *data_root) { (void)data_root; return false; }
bool smoo_install_take_ready_notice(void) { return false; }
bool smoo_install_retry(const char *data_root) { (void)data_root; return false; }
bool smoo_install_local(const char *data_root, const char *zip) { (void)data_root; (void)zip; return false; }
void smoo_install_cancel(void) {}
bool smoo_install_remove(const char *data_root) { (void)data_root; return false; }
bool smoo_install_check_zip(const char *zip, char *why, size_t cap) { (void)zip; (void)why; (void)cap; return false; }
bool smoo_install_check_dir(const char *dir, char *why, size_t cap) { (void)dir; (void)why; (void)cap; return false; }

// ---- ptbr_install.h
void ptbr_install_status(PtbrInstallStatus *out) {
    if (!out) return;
    memset(out, 0, sizeof *out);
    out->state = PTBR_INSTALL_IDLE;
}
bool ptbr_install_start(const char *data_root) { (void)data_root; return false; }
bool ptbr_install_local(const char *data_root, const char *archive) { (void)data_root; (void)archive; return false; }
void ptbr_install_cancel(void) {}
bool ptbr_install_busy(void) { return false; }

// ---- gamebuild.h
bool gamebuild_run(const char *game_dir, const GameBuildOpts *opts, char *why, size_t why_size) {
    (void)game_dir; (void)opts;
    if (why && why_size) strncpy(why, "static PS5 build", why_size - 1);
    return false;
}
bool gamebuild_available(void) { return false; }

// ---- switch2.h
void switch2_start(void) {}
int switch2_battery(uint32_t sdl_id, int *mv) { (void)sdl_id; if (mv) *mv = 0; return 0; }
int switch2_owns(uint32_t sdl_id) { (void)sdl_id; return 0; }
int switch2_rumble_hd(uint32_t sdl_id, const float v[2][4]) { (void)sdl_id; (void)v; return 0; }

// ---- xinput_fallback.h
void xinput_fallback_start(void) {}

// ---- hle/dsu.h
void dsu_start(void) {}
int dsu_status(void) { return 0; }
bool dsu_parse(const uint8_t *p, size_t n, int slot, DsuSample *s) { (void)p; (void)n; (void)slot; (void)s; return false; }
void dsu_to_sdl(const DsuSample *s, float accel[3], float gyro[3]) {
    (void)s;
    if (accel) memset(accel, 0, 12);
    if (gyro) memset(gyro, 0, 12);
}

// ---- hle/manual_http.h
int manual_http_start(const char *root) { (void)root; return 0; }
bool manual_http_take_mode_change(void) { return false; }

// ---- nvn/vulkan/dlss_probe.h (no DLSS on PS5 RDNA2)
void vk_dlss_probe_instance(const char **ext, uint32_t *count, uint32_t capacity) { (void)ext; (void)count; (void)capacity; }
void vk_dlss_probe_device(const VkExtensionProperties *have, uint32_t available,
                          const char **ext, uint32_t *count, uint32_t capacity) {
    (void)have; (void)available; (void)ext; (void)count; (void)capacity;
}
void vk_dlss_probe_run(void) {}
bool vk_temporal_enabled(void) { return false; }
double vk_temporal_scale(void) { return 1.0; }
void vk_temporal_render_size(double vw, double vh, double scale, double *rw, double *rh) {
    if (rw) *rw = vw * scale;
    if (rh) *rh = vh * scale;
}
bool vk_temporal_active_info(uint32_t *in_w, uint32_t *in_h, uint32_t *out_w, uint32_t *out_h) {
    (void)in_w; (void)in_h; (void)out_w; (void)out_h; return false;
}
void vk_dlss_queue_camera(const DlssCamera *camera) { (void)camera; }
void vk_dlss_set_camera(const DlssCamera *camera) { (void)camera; }
void vk_dlss_capture_depth(const TexBackend *depth, uint64_t frame) { (void)depth; (void)frame; }
void vk_dlss_viewport_jitter(const TexBackend *depth, uint64_t frame, float offset[2]) {
    (void)depth; (void)frame;
    if (offset) { offset[0] = 0.0f; offset[1] = 0.0f; }
}
float vk_dlss_surface_lod_bias(const TexBackend *depth) { (void)depth; return 0.0f; }
VkImageView vk_dlss_upscale(VkCommandBuffer cb, const TexBackend *color, VkImageView view,
                            uint32_t ow, uint32_t oh, uint64_t frame) {
    (void)cb; (void)color; (void)ow; (void)oh; (void)frame;
    return view;
}

// FFmpeg 7.1.1 --disable-everything + h264 quirk: h2645_sei.c calls this for HEVC/VVC AFGS1 SEI cleanup
void ff_aom_uninit_film_grain_params(void *s) { (void)s; }
