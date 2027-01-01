/*
 * WynlandOS - what programs pass to the DRM nodes' calls (Linux's drm.h and
 * drm_mode.h): for the kernel's own node (drivers/video/virtgpu_drm.c) and a
 * loaded module's (modules/nvidia).
 */
#pragma once

#include <wynland/types.h>

struct drm_version_u {
    int32_t  version_major, version_minor, version_patchlevel;
    uint32_t _pad;
    uint64_t name_len;  uint64_t name;
    uint64_t date_len;  uint64_t date;
    uint64_t desc_len;  uint64_t desc;
};

struct drm_get_cap_u   { uint64_t capability; uint64_t value; };
struct drm_set_client_cap_u { uint64_t capability; uint64_t value; };
struct drm_prime_handle_u { uint32_t handle; uint32_t flags; int32_t fd; };

struct drm_mode_modeinfo_u {
    uint32_t clock;
    uint16_t hdisplay, hsync_start, hsync_end, htotal, hskew;
    uint16_t vdisplay, vsync_start, vsync_end, vtotal, vscan;
    uint32_t vrefresh, flags, type;
    char     name[32];
};
struct drm_mode_card_res_u {
    uint64_t fb_id_ptr, crtc_id_ptr, connector_id_ptr, encoder_id_ptr;
    uint32_t count_fbs, count_crtcs, count_connectors, count_encoders;
    uint32_t min_width, max_width, min_height, max_height;
};
struct drm_mode_crtc_u {
    uint64_t set_connectors_ptr;
    uint32_t count_connectors, crtc_id, fb_id, x, y, gamma_size, mode_valid;
    struct drm_mode_modeinfo_u mode;
};
struct drm_mode_get_encoder_u { uint32_t encoder_id, encoder_type, crtc_id, possible_crtcs, possible_clones; };
struct drm_mode_get_connector_u {
    uint64_t encoders_ptr, modes_ptr, props_ptr, prop_values_ptr;
    uint32_t count_modes, count_props, count_encoders;
    uint32_t encoder_id, connector_id, connector_type, connector_type_id;
    uint32_t connection, mm_width, mm_height, subpixel, pad;
};
struct drm_mode_fb_cmd_u  { uint32_t fb_id, width, height, pitch, bpp, depth, handle; };
struct drm_mode_fb_cmd2_u {
    uint32_t fb_id, width, height, pixel_format, flags;
    uint32_t handles[4], pitches[4], offsets[4];
    uint64_t modifier[4];
};
struct drm_mode_crtc_page_flip_u { uint32_t crtc_id, fb_id, flags, reserved; uint64_t user_data; };
struct drm_mode_fb_dirty_cmd_u   { uint32_t fb_id, flags, color, num_clips; uint64_t clips_ptr; };
struct drm_mode_create_dumb_u    { uint32_t height, width, bpp, flags, handle, pitch; uint64_t size; };
struct drm_mode_map_dumb_u       { uint32_t handle, pad; uint64_t offset; };
struct drm_mode_get_plane_res_u  { uint64_t plane_id_ptr; uint32_t count_planes; };
struct drm_mode_obj_get_properties_u { uint64_t props_ptr, prop_values_ptr; uint32_t count_props, obj_id, obj_type; };
struct drm_event_vblank_u {
    uint32_t type, length;
    uint64_t user_data;
    uint32_t tv_sec, tv_usec, sequence, crtc_id;
};
struct drm_gem_close_u { uint32_t handle; uint32_t pad; };
