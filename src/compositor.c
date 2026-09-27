#include "compositor.h"
#include "diagnostics.h"
#include "gpu_discovery.h"
#include "drm_backend.h"
#include "output_modes.h"
#include "renderer_gbm_egl.h"
#include <wlr/types/wlr_screencopy_v1.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#include <sys/stat.h>

/* ── Output configuration: use the state-based API (available 0.16+) ──── */
static bool
compositor_configure_output(struct wlr_output *output)
{
    struct wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_custom_mode(&state, 1920, 1080, 60000);
    wlr_output_state_set_enabled(&state, true);
    bool ok = wlr_output_commit_state(output, &state);
    wlr_output_state_finish(&state);
    return ok;
}

static void handle_new_xdg_toplevel(struct wl_listener *listener, void *data);
static void handle_toplevel_commit(struct wl_listener *listener, void *data);
static void handle_toplevel_destroy(struct wl_listener *listener, void *data);
static void handle_new_output(struct wl_listener *listener, void *data);
static void handle_frame(struct wl_listener *listener, void *data);
static void handle_output_present(struct wl_listener *listener, void *data);
static void handle_signal(int sig);

static struct playos_compositor *g_compositor = NULL;

/* ── Per-toplevel surface tracking (Sprint 7) ─────────────────── */
struct playos_toplevel_track {
    struct playos_compositor *c;
    struct wlr_scene_tree    *tree;
    struct wl_client         *client;
    enum playos_trusted_role  role;
    struct wl_list            link;  /* c->toplevels */
    struct wl_listener        commit;
    struct wl_listener        destroy;
};

/* Raise shell, then game, then overlay so the Z order stays
 * shell-bottom / game-middle / overlay-top above the background rect. */
static void
compositor_restack(struct playos_compositor *c)
{
    if (c->shell_tree)
        wlr_scene_node_raise_to_top(&c->shell_tree->node);
    if (c->game_tree)
        wlr_scene_node_raise_to_top(&c->game_tree->node);
    if (c->overlay_tree)
        wlr_scene_node_raise_to_top(&c->overlay_tree->node);
}

/* Resolve a client to its trusted role. Unclaimed clients are only treated
 * as the game while the foreground state machine actually expects one
 * (GAME_STARTING or later). Before any game is expected — e.g. the shell
 * mapping its window before it has registered as trusted — the surface is
 * left unclassified so it is not mistakenly placed in the game tree. */
static enum playos_trusted_role
compositor_role_for_client(struct playos_compositor *c,
                           struct wl_client *client)
{
    if (client == c->shell_client)
        return PLAYOS_ROLE_SHELL;
    if (client == c->overlay_client)
        return PLAYOS_ROLE_OVERLAY;

    switch (c->fg_state) {
    case PLAYOS_FG_GAME_STARTING:
    case PLAYOS_FG_GAME_FOREGROUND:
    case PLAYOS_FG_PLAYOS_UI_FOREGROUND_WITH_GAME_BACKGROUND:
    case PLAYOS_FG_TERMINATING_GAME:
        return PLAYOS_ROLE_GAME;
    default:
        return PLAYOS_ROLE_NONE;
    }
}

/* Re-resolve every tracked toplevel's role from the current
 * trusted-client claims and rebuild shell/game/overlay tree pointers. */
void
playos_compositor_reclassify_toplevels(struct playos_compositor *c)
{
    struct playos_toplevel_track *track;

    c->shell_tree   = NULL;
    c->game_tree    = NULL;
    c->overlay_tree = NULL;

    wl_list_for_each(track, &c->toplevels, link) {
        track->role = compositor_role_for_client(c, track->client);

        if (track->role == PLAYOS_ROLE_SHELL && !c->shell_tree)
            c->shell_tree = track->tree;
        else if (track->role == PLAYOS_ROLE_GAME && !c->game_tree)
            c->game_tree = track->tree;
        else if (track->role == PLAYOS_ROLE_OVERLAY && !c->overlay_tree)
            c->overlay_tree = track->tree;
    }

    compositor_restack(c);
    playos_state_refresh(c);
}

void
playos_compositor_init(struct playos_compositor *c, enum playos_backend backend)
{
    memset(c, 0, sizeof(*c));
    c->backend_type = backend;
    c->state        = PLAYOS_STATE_STARTING;
    c->running      = false;
    c->socket_name  = "playos-0";

    /* Pre-init listener links so wl_list_remove() in destroy is a safe
     * no-op for listeners that were never attached */
    wl_list_init(&c->new_output.link);
    wl_list_init(&c->new_xdg_surface.link);
    wl_list_init(&c->new_input.link);
    wl_list_init(&c->frame.link);
    wl_list_init(&c->toplevels);
    wl_list_init(&c->overlay_resources);
    wl_list_init(&c->text_resources);
    c->text_requester = NULL;
    c->shell_pid      = 0;
    c->game_pid       = 0;

    /* Sprint 7: foreground state machine + compositor.sock IPC client */
    c->compositor_sock_fd     = -1;
    c->ipc_source             = NULL;
    c->ipc_reconnect_timer    = NULL;
    c->ipc_reconnect_delay_ms = 100;
    playos_state_init(c);

    /* Must come after the memset above: it installs the notify handlers for
     * the trusted-client destroy listeners. Without this call both listeners
     * sit at notify == NULL, wl_client_add_destroy_listener() still registers
     * them, and libwayland's wl_client_destroy() then calls through NULL when
     * the client disconnects - a SIGSEGV at rip 0x0 that took the whole
     * compositor down the first time the overlay exited (installer handoff). */
    playos_trusted_client_init(c);
}

/* S14 F3: recovery must not depend on the GPU stack. `PLAYOS_RENDERER=pixman`
 * (set by init when it enters the recovery UI) forces the software renderer;
 * anything else keeps wlroots' automatic choice. */
static void
compositor_apply_renderer_preference(void)
{
    const char *pref = getenv("PLAYOS_RENDERER");
    if (!pref || !pref[0] || strcmp(pref, "auto") == 0)
        return;

    setenv("WLR_RENDERER", pref, 1);
    wlr_log(WLR_INFO, "playos-compositor: renderer forced to '%s'", pref);
}

/* Pick the DRM device to drive, without touching the display yet: the real GPU
 * when it is usable, otherwise the first card that has a usable output - which
 * on a machine whose GPU driver failed is SimplEDRM over the firmware
 * framebuffer (S14 F3). Probing first means the backend is created exactly
 * once; retrying after wlr_renderer_init_wl_display() would register wl_shm and
 * dmabuf globals twice and abort. */
static int
compositor_probe_drm_card(char *out, size_t outsz, int *w, int *h)
{
    struct playos_gpu gpu;
    if (playos_gpu_discover(&gpu) == 0 && gpu.valid) {
        struct playos_output_config cfg;
        int ok = playos_output_select_from_fd(gpu.card_fd, &cfg) == 0;
        snprintf(out, outsz, "%s", gpu.card_path);
        if (ok && w && h) { *w = cfg.width; *h = cfg.height; }
        playos_gpu_close(&gpu);
        wlr_log(WLR_INFO, "playos-compositor: DRM device %s (discovered GPU)", out);
        return 0;
    }

    DIR *d = opendir("/dev/dri");
    if (!d)
        return -1;

    struct dirent *e;
    int found = -1;
    while ((e = readdir(d)) != NULL) {
        if (strncmp(e->d_name, "card", 4) != 0)
            continue;

        char path[64];
        snprintf(path, sizeof(path), "/dev/dri/%s", e->d_name);

        int fd = open(path, O_RDWR | O_CLOEXEC);
        if (fd < 0)
            continue;

        struct playos_output_config cfg;
        if (playos_output_select_from_fd(fd, &cfg) == 0) {
            snprintf(out, outsz, "%s", path);
            if (w && h) { *w = cfg.width; *h = cfg.height; }
            wlr_log(WLR_INFO,
                    "playos-compositor: DRM device %s (no accelerated GPU - "
                    "software path, e.g. SimplEDRM)", out);
            found = 0;
        }
        close(fd);
        if (found == 0)
            break;
    }
    closedir(d);
    return found;
}

int
playos_compositor_start(struct playos_compositor *c)
{
    g_compositor = c;

    playos_diag_log_phase(PLAYOS_DIAG_PHASE_INIT,
                          "compositor starting");

    /* Create Wayland display */
    c->display = wl_display_create();
    if (!c->display) {
        playos_diag_fatal(PLAYOS_DIAG_PHASE_INIT,
                          "failed to create wl_display");
        return -1;
    }
    c->event_loop = wl_display_get_event_loop(c->display);

    /* ── Backend selection ──────────────────────────── */
    compositor_apply_renderer_preference();

    if (c->backend_type == PLAYOS_BACKEND_DRM) {
        /* Native DRM/KMS path (Sprint 4) */
        playos_diag_log_phase(PLAYOS_DIAG_PHASE_BACKEND_START,
                              "using native DRM/KMS backend");

        /* GPU discovery (ADR-0008)
         * Retry up to 10 times (5s) — GPU driver may not be ready yet */
        struct playos_gpu gpu;
        int gpu_attempts = 0;
        while (gpu_attempts < 10) {
            if (playos_gpu_discover(&gpu) == 0 && gpu.valid)
                break;
            if (gpu_attempts == 0)
                wlr_log(WLR_INFO, "GPU discovery: waiting for DRM devices...");
            usleep(500000);  /* 500ms poll */
            gpu_attempts++;
        }

        if (!gpu.valid) {
            /* No accelerated GPU. Before giving up on having a display, look for
             * any DRM device with an output - on a machine whose GPU driver
             * failed that is SimplEDRM over the firmware framebuffer, which is
             * exactly the F3 case: recovery must still be visible. */
            playos_diag_log_fallback("simpledrm",
                                     "GPU discovery failed after 5s, using the software path");
            char card[64];
            int pw = 0, ph = 0;
            if (compositor_probe_drm_card(card, sizeof(card), &pw, &ph) != 0) {
                playos_diag_log_fallback("headless",
                                         "no DRM device with an output, falling back to headless");
                setenv("WLR_BACKENDS", "headless", 1);
                c->backend = wlr_backend_autocreate(c->event_loop, NULL);
                if (!c->backend) {
                    playos_diag_fatal(PLAYOS_DIAG_PHASE_FALLBACK,
                                      "headless fallback also failed");
                    wl_display_destroy(c->display);
                    return -1;
                }
                /* A backend is useless without a renderer and an allocator:
                 * wlr_output_init_render() asserts on NULL and aborts. */
                setenv("WLR_RENDERER", "pixman", 1);
                c->renderer = wlr_renderer_autocreate(c->backend);
                if (c->renderer)
                    wlr_renderer_init_wl_display(c->renderer, c->display);
                c->allocator = wlr_allocator_autocreate(c->backend, c->renderer);
                if (!c->renderer || !c->allocator) {
                    playos_diag_fatal(PLAYOS_DIAG_PHASE_FALLBACK,
                                      "headless renderer/allocator creation failed");
                    wl_display_destroy(c->display);
                    return -1;
                }
                wlr_log(WLR_INFO, "playos-compositor: using headless fallback");
            } else {
                if (pw && ph) {
                    c->output_width  = pw;
                    c->output_height = ph;
                }
                setenv("WLR_DRM_DEVICES", card, 1);
                if (playos_drm_backend_start(c, c->event_loop, c->display) != 0) {
                    playos_diag_fatal(PLAYOS_DIAG_PHASE_FALLBACK,
                                      "software display path failed");
                    wl_display_destroy(c->display);
                    return -1;
                }
            }
        } else {
            /* Select best output using the discovered GPU */
            struct playos_output_config output_cfg;
            if (playos_output_select_from_fd(gpu.card_fd, &output_cfg) == 0) {
                c->output_width       = output_cfg.width;
                c->output_height      = output_cfg.height;
                c->output_refresh_mhz = output_cfg.refresh_mhz;
                c->output_scale_100   = output_cfg.scale_100;
            }

            /* Guide wlroots to the correct device via WLR_DRM_DEVICES */
            setenv("WLR_DRM_DEVICES", gpu.card_path, 1);

            /* Close the discovery fd — wlroots will open its own fd
             * to the same device when the DRM backend starts. */
            playos_gpu_close(&gpu);

            /* DRM backend init — uses the discovered GPU */
            if (playos_drm_backend_start(c, c->event_loop, c->display) != 0) {
                playos_diag_log_fallback("headless",
                                         "DRM backend start failed");
                setenv("WLR_BACKENDS", "headless", 1);
                c->backend = wlr_backend_autocreate(c->event_loop, NULL);
                if (!c->backend) {
                    wl_display_destroy(c->display);
                    return -1;
                }
                /* Recreate renderer/allocator for headless */
                c->renderer = wlr_renderer_autocreate(c->backend);
                if (c->renderer)
                    wlr_renderer_init_wl_display(c->renderer, c->display);
                c->allocator = wlr_allocator_autocreate(c->backend, c->renderer);
            }
        }
    } else {
        /* Headless or nested Wayland (Sprint 2 path) */
        if (c->backend_type == PLAYOS_BACKEND_HEADLESS)
            setenv("WLR_BACKENDS", "headless", 1);
        else
            setenv("WLR_BACKENDS", "wayland", 1);

        playos_diag_log_phase(PLAYOS_DIAG_PHASE_BACKEND_START,
                              c->backend_type == PLAYOS_BACKEND_HEADLESS
                              ? "using headless backend" : "using nested Wayland backend");

        c->backend = wlr_backend_autocreate(c->event_loop, NULL);
        if (!c->backend) {
            playos_diag_fatal(PLAYOS_DIAG_PHASE_BACKEND_START,
                              "failed to create backend");
            wl_display_destroy(c->display);
            return -1;
        }

        /* Renderer and allocator */
        c->renderer = wlr_renderer_autocreate(c->backend);
        if (!c->renderer) {
            playos_diag_fatal(PLAYOS_DIAG_PHASE_BACKEND_START,
                              "failed to create renderer");
            wl_display_destroy(c->display);
            return -1;
        }
        wlr_renderer_init_wl_display(c->renderer, c->display);

        c->allocator = wlr_allocator_autocreate(c->backend, c->renderer);
        if (!c->allocator) {
            playos_diag_fatal(PLAYOS_DIAG_PHASE_BACKEND_START,
                              "failed to create allocator");
            wl_display_destroy(c->display);
            return -1;
        }
    }

    /* ── Query renderer diagnostics (Sprint 4) ───────── */
    fprintf(stderr, "compositor: renderer created, querying...\n");
    if (c->renderer) {
        struct playos_renderer_info rinfo;
        playos_renderer_query(c->renderer, &rinfo);
    }
    fprintf(stderr, "compositor: renderer query done\n");

    /* ── Scene graph ─────────────────────────────────── */
    fprintf(stderr, "compositor: creating scene...\n");
    c->scene = wlr_scene_create();
    if (!c->scene) {
        playos_diag_fatal(PLAYOS_DIAG_PHASE_INIT,
                          "failed to create scene");
        wl_display_destroy(c->display);
        return -1;
    }

    /* ── Output layout ───────────────────────────────── */
    c->output_layout = wlr_output_layout_create(c->display);
    if (!c->output_layout) {
        playos_diag_fatal(PLAYOS_DIAG_PHASE_INIT,
                          "failed to create output layout");
        wl_display_destroy(c->display);
        return -1;
    }

    /* ── Compositor (wl_compositor global) ───────────── */
    wlr_compositor_create(c->display, 6, c->renderer);

    /* ── XDG shell ───────────────────────────────────── */
    c->xdg_shell = wlr_xdg_shell_create(c->display, 3);
    if (!c->xdg_shell) {
        playos_diag_fatal(PLAYOS_DIAG_PHASE_INIT,
                          "failed to create xdg_shell");
        wl_display_destroy(c->display);
        return -1;
    }

    /* ── Screencopy (Sprint 14 screenshots) ──────────── */
    /* Exposes zwlr_screencopy_manager_v1 so a trusted client (the shell) can
     * capture the composited output. This is the only way a screenshot can
     * include a running game's surface — a client that reads its own
     * framebuffer only ever sees itself. */
    if (!wlr_screencopy_manager_v1_create(c->display))
        wlr_log(WLR_ERROR, "playos-compositor: failed to create screencopy "
                "manager — full-output screenshots unavailable");

    /* ── Minimal seat ────────────────────────────────── */
    c->seat = wlr_seat_create(c->display, "seat0");
    if (!c->seat) {
        playos_diag_fatal(PLAYOS_DIAG_PHASE_INIT,
                          "failed to create seat");
        wl_display_destroy(c->display);
        return -1;
    }

    /* ── PlayOS trusted protocol manager ─────────────── */
    if (playos_manager_create(c) != 0) {
        playos_diag_fatal(PLAYOS_DIAG_PHASE_INIT,
                          "failed to create playos_manager global");
        wl_display_destroy(c->display);
        return -1;
    }

    /* ── PlayOS trusted overlay protocol ─────────────── */
    if (playos_overlay_create(c) != 0) {
        playos_diag_fatal(PLAYOS_DIAG_PHASE_INIT,
                          "failed to create playos_overlay global");
        wl_display_destroy(c->display);
        return -1;
    }

    /* ── PlayOS text-entry (OSK) broker ──────────────── */
    if (playos_text_create(c) != 0) {
        playos_diag_fatal(PLAYOS_DIAG_PHASE_INIT,
                          "failed to create playos_text global");
        wl_display_destroy(c->display);
        return -1;
    }

    /* ── Setup listeners ─────────────────────────────── */
    c->new_output.notify = handle_new_output;
    wl_signal_add(&c->backend->events.new_output, &c->new_output);

    c->new_xdg_surface.notify = handle_new_xdg_toplevel;
    wl_signal_add(&c->xdg_shell->events.new_toplevel, &c->new_xdg_surface);

    /* Sprint 7: system button intercept (registered before backend start so
     * keyboards advertised during wlr_backend_start() are not missed). */
    playos_system_button_init(c);
    playos_input_init(c);

    /* ── Create Wayland socket ───────────────────────── */
    setenv("XDG_RUNTIME_DIR", "/run/playos", 0);

    if (wl_display_add_socket(c->display, c->socket_name) < 0) {
        playos_diag_fatal(PLAYOS_DIAG_PHASE_INIT,
                          "failed to add Wayland socket");
        wl_display_destroy(c->display);
        return -1;
    }

    /* libwayland-server creates the socket owner-writable (0755 under the
     * default umask). Games run as playos-game (uid 1001), not root, so an
     * owner-only socket would make every unprivileged game's
     * wl_display_connect() fail with EACCES ("Failed to connect to Wayland
     * display"). Open the socket so the sandboxed game identity can reach
     * the compositor; per-client trust is enforced at the playos_manager_v1
     * protocol bind (SO_PEERCRED against playos-trusted), not at the socket. */
    {
        char sockpath[256];
        snprintf(sockpath, sizeof(sockpath), "/run/playos/%s",
                 c->socket_name);
        if (chmod(sockpath, 0666) != 0) {
            playos_diag_fatal(PLAYOS_DIAG_PHASE_INIT,
                              "failed to chmod Wayland socket");
            wl_display_destroy(c->display);
            return -1;
        }
    }

    /* ── Start backend ───────────────────────────────── */
    fprintf(stderr, "compositor: starting backend...\n");
    if (!wlr_backend_start(c->backend)) {
        playos_diag_fatal(PLAYOS_DIAG_PHASE_BACKEND_START,
                          "failed to start backend");
        wl_display_destroy(c->display);
        return -1;
    }

    /* ── Signal readiness ────────────────────────────── */
    playos_readiness_signal(c);

    c->state   = PLAYOS_STATE_READY;
    c->running = true;

    /* Sprint 7: connect to playos-init's compositor.sock server */
    playos_compositor_ipc_start(c);

    wlr_log(WLR_INFO, "playos-compositor: ready, socket=%s, backend=%s",
            c->socket_name,
            c->backend_type == PLAYOS_BACKEND_HEADLESS ? "headless" :
            c->backend_type == PLAYOS_BACKEND_WAYLAND ? "wayland" : "drm");

    playos_diag_log_phase(PLAYOS_DIAG_PHASE_RUNNING,
                          "compositor ready");

    /* SIGTERM handling for clean shutdown */
    signal(SIGTERM, handle_signal);
    signal(SIGINT,  handle_signal);

    return 0;
}

void
playos_compositor_run(struct playos_compositor *c)
{
    (void)c;
    wl_display_run(c->display);
}

void
playos_compositor_destroy(struct playos_compositor *c)
{
    if (!c)
        return;
    c->running = false;
    c->state   = PLAYOS_STATE_SHUTTING_DOWN;

    /* Detach listeners before wl_display_destroy — wlroots 0.20 asserts
     * that signal listener lists are empty when objects are freed */
    wl_list_remove(&c->new_output.link);
    wl_list_remove(&c->new_xdg_surface.link);
    wl_list_remove(&c->new_input.link);

    /* Sprint 17 T1: drop the cursor listeners + cursor before the display goes. */
    playos_input_finish(c);
    wl_list_remove(&c->frame.link);
    wl_list_remove(&c->present.link);

    /* Sprint 7: disconnect compositor.sock IPC */
    playos_compositor_ipc_stop(c);

    if (c->display)
        wl_display_destroy(c->display);

    g_compositor = NULL;
}

/* ── Listeners ──────────────────────────────────────────── */

static void
handle_new_output(struct wl_listener *listener, void *data)
{
    struct playos_compositor *c = g_compositor;
    struct wlr_output *output = data;

    (void)listener;

    fprintf(stderr, "compositor: new output '%s' (%dx%d)\n",
            output->name, output->width, output->height);
    wlr_log(WLR_INFO, "playos-compositor: new output '%s'", output->name);

    /* Attach renderer/allocator to the output — required by wlroots
     * 0.20 before any rendering (wlr_scene_output_commit) on it */
    if (!wlr_output_init_render(output, c->allocator, c->renderer)) {
        wlr_log(WLR_ERROR, "playos-compositor: failed to attach renderer "
                "to output '%s'", output->name);
        return;
    }

    /* Set output mode if needed for headless */
    if (c->backend_type == PLAYOS_BACKEND_HEADLESS) {
        if (!compositor_configure_output(output))
            return;
    }

    /* For DRM backend, explicitly set the preferred or discovered mode.
     * This prevents wlroots from picking a suboptimal fallback mode. */
    if (c->backend_type == PLAYOS_BACKEND_DRM) {
        struct wlr_output_mode *preferred = NULL;

        /* Try to match the discovered output config */
        if (c->output_width > 0 && c->output_height > 0 && c->output_refresh_mhz > 0) {
            struct wlr_output_mode *mode;
            wl_list_for_each(mode, &output->modes, link) {
                if (mode->width == c->output_width &&
                    mode->height == c->output_height &&
                    (int)(mode->refresh / 1000) == (c->output_refresh_mhz / 1000)) {
                    preferred = mode;
                    break;
                }
            }
        }

        /* Fall back to the connector's preferred mode */
        if (!preferred) {
            struct wlr_output_mode *mode;
            wl_list_for_each(mode, &output->modes, link) {
                if (mode->preferred) {
                    preferred = mode;
                    break;
                }
            }
        }

        /* If we found a mode, set it; otherwise let wlroots pick */
        if (preferred) {
            struct wlr_output_state state;
            wlr_output_state_init(&state);
            wlr_output_state_set_mode(&state, preferred);
            wlr_output_state_set_enabled(&state, true);
            wlr_output_commit_state(output, &state);
            wlr_output_state_finish(&state);
            wlr_log(WLR_INFO, "playos-compositor: output '%s' set to %dx%d@%dHz",
                    output->name,
                    preferred->width, preferred->height,
                    (int)(preferred->refresh / 1000));
        }
    }

    /* Add output to layout */
    struct wlr_output_layout_output *lo =
        wlr_output_layout_add_auto(c->output_layout, output);
    if (!lo)
        return;

    /* Create scene output for this output */
    struct wlr_scene_output *scene_output =
        wlr_scene_output_create(c->scene, output);
    if (!scene_output) {
        wlr_log(WLR_ERROR, "playos-compositor: failed to create scene output");
        return;
    }

    /* ── Background rect: PlayOS blue, always visible ──── */
    float bg_color[4] = { 0.08f, 0.16f, 0.30f, 1.0f }; /* #15304D */
    struct wlr_scene_rect *bg = wlr_scene_rect_create(
        &c->scene->tree, output->width, output->height, bg_color);

    /* A background belongs at the bottom. It was appended after the role trees,
     * so it sat on top in child order: invisible (fully transparent colour) but
     * first in every hit-test, which silently killed all pointer and touch input
     * (Sprint 17 T1). Lowering it keeps the scene order honest - background,
     * game, shell, overlay - and is what any hit-test should have expected. */
    wlr_scene_node_lower_to_bottom(&bg->node);
    if (bg) {
        wlr_scene_node_set_position(&bg->node, 0, 0);
        wlr_scene_node_lower_to_bottom(&bg->node);
    }

    /* Register frame listener for diagnostic logging */
    c->frame.notify = handle_frame;
    wl_signal_add(&output->events.frame, &c->frame);

    /* S14 P3: direct-scanout observability */
    c->present.notify = handle_output_present;
    wl_signal_add(&output->events.present, &c->present);

    /* Kick off the render loop — guarantees a first frame even if the
     * backend doesn't emit one spontaneously after the modeset */
    wlr_output_schedule_frame(output);

    wlr_log(WLR_INFO, "playos-compositor: output '%s' added to layout "
            "(%dx%d), scene output created",
            output->name, output->width, output->height);
    c->state = PLAYOS_STATE_RUNNING;
}

static void
handle_new_xdg_toplevel(struct wl_listener *listener, void *data)
{
    struct playos_compositor *c = g_compositor;
    struct wlr_xdg_toplevel *toplevel = data;
    struct wlr_xdg_surface *xdg_surface = toplevel->base;
    struct wl_client *client = wl_resource_get_client(xdg_surface->resource);

    (void)listener;

    wlr_log(WLR_INFO, "playos-compositor: new xdg_toplevel surface");

    struct wlr_scene_tree *tree =
        wlr_scene_xdg_surface_create(&c->scene->tree, xdg_surface);
    if (!tree) {
        wlr_log(WLR_ERROR, "playos-compositor: failed to add surface to scene");
        return;
    }

    wlr_scene_node_set_position(&tree->node, 0, 0);

    struct playos_toplevel_track *track = calloc(1, sizeof(*track));
    if (!track) {
        wlr_log(WLR_ERROR, "playos-compositor: out of memory tracking toplevel");
        wlr_scene_node_destroy(&tree->node);
        return;
    }

    track->c      = c;
    track->tree   = tree;
    track->client = client;

    /* Append in chronological order; reclassification below resolves each
     * surface's role and rebuilds the shell/game/overlay tree pointers. */
    wl_list_insert(c->toplevels.prev, &track->link);

    track->commit.notify = handle_toplevel_commit;
    wl_signal_add(&xdg_surface->surface->events.commit, &track->commit);

    track->destroy.notify = handle_toplevel_destroy;
    wl_signal_add(&xdg_surface->events.destroy, &track->destroy);

    playos_compositor_reclassify_toplevels(c);

    const char *role_name =
        track->role == PLAYOS_ROLE_SHELL   ? "shell"     :
        track->role == PLAYOS_ROLE_OVERLAY ? "overlay"   :
        track->role == PLAYOS_ROLE_GAME    ? "game"      : "unclaimed";

    wlr_log(WLR_INFO, "playos-compositor: %s surface added to scene (role %d)",
            role_name, (int)track->role);
}

static void
handle_toplevel_commit(struct wl_listener *listener, void *data)
{
    struct playos_toplevel_track *track =
        wl_container_of(listener, track, commit);
    struct playos_compositor *c = track->c;
    struct wlr_surface *surface = data;
    struct wlr_xdg_surface *xdg_surface =
        wlr_xdg_surface_try_from_wlr_surface(surface);

    if (!xdg_surface || xdg_surface->role != WLR_XDG_SURFACE_ROLE_TOPLEVEL)
        return;

    /* On the initial commit the compositor must reply with a configure
     * so the client can map. PlayOS surfaces are fullscreen: size them
     * to the output (0,0 lets the client pick, e.g. on headless). */
    if (xdg_surface->initial_commit) {
        int w = c->output_width > 0 ? c->output_width : 0;
        int h = c->output_height > 0 ? c->output_height : 0;
        wlr_xdg_toplevel_set_size(xdg_surface->toplevel, w, h);
    }

    /* S14 P2: count frames per role. The first commit only maps the surface,
     * so it is not a frame. */
    if (!xdg_surface->initial_commit) {
        switch (track->role) {
        case PLAYOS_ROLE_SHELL:
            c->fps_commits_shell++;
            break;
        case PLAYOS_ROLE_GAME:
            c->fps_commits_game++;
            break;
        default:
            break;
        }
    }

    /* Sprint 7 first-frame rule: a game's first committed buffer while we
     * are waiting in GAME_STARTING means the surface is ready. */
    if (track->role == PLAYOS_ROLE_GAME &&
        xdg_surface->surface->current.buffer != NULL) {
        /* Sprint 17: remember the game's pid so its text requests can be
         * matched to the foreground client (libplayos binds playos_text_v1 on
         * the game's own connection, so the match is by pid). */
        playos_text_note_game_client(c, track->client);
        playos_state_game_surface_ready(c);
    }
}

static void
handle_toplevel_destroy(struct wl_listener *listener, void *data)
{
    struct playos_toplevel_track *track =
        wl_container_of(listener, track, destroy);
    struct playos_compositor *c = track->c;
    enum playos_trusted_role role = track->role;

    (void)data;

    if (role == PLAYOS_ROLE_SHELL && c->shell_tree == track->tree)
        c->shell_tree = NULL;
    else if (role == PLAYOS_ROLE_GAME && c->game_tree == track->tree)
        c->game_tree = NULL;
    else if (role == PLAYOS_ROLE_OVERLAY && c->overlay_tree == track->tree)
        c->overlay_tree = NULL;

    wl_list_remove(&track->commit.link);
    wl_list_remove(&track->destroy.link);
    wl_list_remove(&track->link);

    free(track);

    if (role == PLAYOS_ROLE_GAME)
        playos_state_game_exited(c, false);
    else
        playos_state_refresh(c);

    compositor_restack(c);
}

/* S14 P3: presentation events tell us how a frame reached the panel. Zero-copy
 * means the output presented a client buffer without the renderer copying it,
 * i.e. the direct-scanout path. Only frames actually presented are counted, so
 * vsync-dropped commits cannot dilute the ratio. */
static void
handle_output_present(struct wl_listener *listener, void *data)
{
    struct playos_compositor *c = wl_container_of(listener, c, present);
    struct wlr_output_event_present *ev = data;

    if (!ev->presented)
        return;

    if (ev->flags & WLR_OUTPUT_PRESENT_ZERO_COPY)
        c->present_zero_copy++;
    else
        c->present_copied++;
}

static void
handle_frame(struct wl_listener *listener, void *data)
{
    (void)listener;
    struct playos_compositor *c = g_compositor;
    struct wlr_output *output = data;

    /* Render the scene onto this output. wlr_scene_output_commit() is
     * what actually draws and queues a buffer for scanout — without it
     * no frame is ever presented and, since DRM frame events are driven
     * by completed page flips, the frame event loop never starts either
     * (output stays black). */
    struct wlr_scene_output *scene_output =
        wlr_scene_get_scene_output(c->scene, output);
    if (!scene_output)
        return;

    wlr_scene_output_commit(scene_output, NULL);

    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    wlr_scene_output_send_frame_done(scene_output, &now);

    /* S14 P2: once a second, log how many frames each role committed. This is
     * the in-game FPS instrumentation - it needs nothing from the client, so it
     * also covers non-cooperative games. scripts/perf-baseline.sh parses it. */
    double now_s = (double)now.tv_sec + (double)now.tv_nsec * 1e-9;
    if (c->fps_window_start == 0.0)
        c->fps_window_start = now_s;
    if (now_s - c->fps_window_start >= 1.0) {
        wlr_log(WLR_INFO,
                "fps shell=%u game=%u (commits/s) present zero-copy=%u copied=%u",
                c->fps_commits_shell, c->fps_commits_game,
                c->present_zero_copy, c->present_copied);
        c->fps_commits_shell = 0;
        c->fps_commits_game = 0;
        c->present_zero_copy = 0;
        c->present_copied = 0;
        c->fps_window_start = now_s;
    }
}

static void
handle_signal(int sig)
{
    if (g_compositor) {
        wlr_log(WLR_INFO, "playos-compositor: received signal %d, shutting down", sig);
        wl_display_terminate(g_compositor->display);
    }
}
