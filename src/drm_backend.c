#include "drm_backend.h"
#include "diagnostics.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/**
 * drm_backend.c — Native DRM/KMS backend initialization
 *
 * Creates the wlroots DRM backend, sets up renderer/allocator.
 * Output selection is handled by the compositor's new_output listener.
 */

int
playos_drm_backend_start(struct playos_compositor *c,
                         struct wl_event_loop *event_loop,
                         struct wl_display *display)
{
    playos_diag_log_phase(PLAYOS_DIAG_PHASE_BACKEND_START,
                          "initializing native DRM/KMS backend");

    /* Set wlroots to use DRM backend */
    /* WLR_BACKENDS replaces wlroots' auto-detection rather than adding to it, so
     * naming only "drm" also dropped the libinput backend. With it, wlroots
     * created no input devices at all and the seat stayed empty - verified
     * 2026-09-25: the compositor logged zero attaches while the panel was live as
     * an evdev node and libseat had opened a seat fine. Naming libinput restores
     * enumeration for pointer, touch and keyboard (Sprint 17 needs all three). */
    setenv("WLR_BACKENDS", "drm,libinput", 1);

    /* Create DRM backend */
    c->backend = wlr_backend_autocreate(event_loop, NULL);
    if (!c->backend) {
        playos_diag_log_fallback("simpledrm",
                                 "DRM backend autocreate failed");
        return playos_diag_fatal(PLAYOS_DIAG_PHASE_BACKEND_START,
                                 "failed to create DRM backend");
    }

    playos_diag_log_phase(PLAYOS_DIAG_PHASE_BACKEND_START,
                          "DRM backend created");

    /* Create renderer with GBM/EGL context.
     *
     * S14 F3: if the accelerated renderer cannot be created (broken EGL/GL, no
     * GBM, software-only device such as SimplEDRM) retry with the pixman
     * renderer. It is compiled into libwlroots (render/pixman), needs no GPU,
     * and the DRM backend drives it through dumb buffers - which is what lets
     * a recovery menu appear on a machine whose graphics are the broken part.
     * Safe to retry here: the renderer has not been exposed to the display yet
     * (wlr_renderer_init_wl_display runs after this), so no wl_shm/dmabuf
     * globals are duplicated. */
    fprintf(stderr, "compositor: creating renderer...\n");
    c->renderer = wlr_renderer_autocreate(c->backend);
    if (!c->renderer) {
        wlr_log(WLR_ERROR, "playos-compositor: accelerated renderer unavailable - "
                           "retrying with the pixman (software) renderer");
        setenv("WLR_RENDERER", "pixman", 1);
        c->renderer = wlr_renderer_autocreate(c->backend);
    }
    if (!c->renderer) {
        return playos_diag_fatal(PLAYOS_DIAG_PHASE_BACKEND_START,
                                 "failed to create renderer (gles2 and pixman)");
    }
    fprintf(stderr, "compositor: renderer created, init wl_display...\n");
    wlr_renderer_init_wl_display(c->renderer, display);

    /* Create allocator */
    c->allocator = wlr_allocator_autocreate(c->backend, c->renderer);
    if (!c->allocator) {
        return playos_diag_fatal(PLAYOS_DIAG_PHASE_BACKEND_START,
                                 "failed to create allocator");
    }

    playos_diag_log_phase(PLAYOS_DIAG_PHASE_RENDERER_INIT,
                          "DRM/KMS backend initialized successfully");

    return 0;
}
