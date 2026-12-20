#ifndef PLAYOS_COMPOSITOR_H
#define PLAYOS_COMPOSITOR_H

#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/render/allocator.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/util/log.h>

/* Forward declarations for optional DRM/graphics modules */
#include "diagnostics.h"
#include "perf_stats.h"

/**
 * Backend selection for the compositor.
 */
enum playos_backend {
    PLAYOS_BACKEND_HEADLESS,
    PLAYOS_BACKEND_WAYLAND,
    PLAYOS_BACKEND_DRM,
};

/**
 * Compositor lifecycle states.
 */
enum playos_compositor_state {
    PLAYOS_STATE_STARTING,
    PLAYOS_STATE_READY,
    PLAYOS_STATE_RUNNING,
    PLAYOS_STATE_SHUTTING_DOWN,
};

/**
 * Foreground state machine (Sprint 7).
 *
 * Tracks which surface is in the foreground: shell, game, or the PlayOS
 * overlay UI. This is orthogonal to the process lifecycle states above.
 */
enum playos_foreground_state {
    PLAYOS_FG_SHELL_FOREGROUND,
    PLAYOS_FG_GAME_STARTING,
    PLAYOS_FG_GAME_FOREGROUND,
    PLAYOS_FG_PLAYOS_UI_FOREGROUND_WITH_GAME_BACKGROUND,
    PLAYOS_FG_TERMINATING_GAME,
};

/**
 * Trusted client roles.
 */
enum playos_trusted_role {
    PLAYOS_ROLE_NONE,
    PLAYOS_ROLE_SHELL,
    PLAYOS_ROLE_OVERLAY,
    PLAYOS_ROLE_GAME,
};

/* ── compositor.sock IPC message types (Sprint 7) ──────────────── */
/* init → compositor */
#define PLAYOS_COMPOSITOR_MSG_SET_EXPECTED_GAME    "SetExpectedGame"
#define PLAYOS_COMPOSITOR_MSG_CLEAR_EXPECTED_GAME  "ClearExpectedGame"
#define PLAYOS_COMPOSITOR_MSG_FORCE_TERMINATE_GAME "ForceTerminateGame"
#define PLAYOS_COMPOSITOR_MSG_SHOW_OVERLAY         "ShowOverlay"
#define PLAYOS_COMPOSITOR_MSG_HIDE_OVERLAY         "HideOverlay"
/* compositor → init */
#define PLAYOS_COMPOSITOR_MSG_GAME_SURFACE_READY   "GameSurfaceReady"
#define PLAYOS_COMPOSITOR_MSG_STATE_CHANGED        "CompositorStateChanged"

/**
 * Central compositor state — no global mutable variables.
 */
struct playos_input;

struct playos_compositor {
    /* Wayland core */
    struct wl_display        *display;
    struct wl_event_loop     *event_loop;

    /* wlroots */
    struct wlr_backend       *backend;
    struct wlr_renderer      *renderer;
    struct wlr_allocator     *allocator;
    struct wlr_scene         *scene;
    struct wlr_output_layout *output_layout;
    struct wlr_xdg_shell     *xdg_shell;
    struct wlr_seat          *seat;

    /* Session */
    enum playos_backend       backend_type;
    enum playos_compositor_state state;
    bool                      running;
    const char               *socket_name;

    /* Trusted client tracking */
    struct wl_client         *shell_client;
    struct wl_client         *overlay_client;
    struct wl_resource       *overlay_resource;
    struct wl_list            overlay_resources;  /* bound playos_overlay_v1 clients */
    enum playos_trusted_role  pending_role;
    /* Release the role when the client disconnects, otherwise a restarted
     * shell/overlay can never claim it again ("role already taken"). */
    struct wl_listener        shell_client_destroy;
    struct wl_listener        overlay_client_destroy;

    /* Sprint 7 foreground state machine */
    enum playos_foreground_state fg_state;
    char                       expected_launch_token[64];
    char                       expected_game_id[256];
    struct wlr_scene_tree     *shell_tree;
    struct wlr_scene_tree     *game_tree;
    struct wlr_scene_tree     *overlay_tree;
    struct wl_list             toplevels;   /* tracked xdg toplevels */

    /* Sprint 17 T1: pointer + touch forwarding (owned by src/input.c) */
    struct playos_input      *input;
    bool                       game_surface_ready;
    bool                       overlay_visible;

    /* Sprint 17: text entry / OSK broker (owned by src/text_input.c).
     * text_requester is the active request, or NULL. shell_pid/game_pid come
     * from the clients' connections (wl_client_get_credentials) and are how a
     * request is matched to the foreground client. */
    struct wl_list             text_resources;   /* bound playos_text_v1 clients */
    struct wl_resource        *text_requester;
    pid_t                      shell_pid;
    pid_t                      game_pid;

    /* compositor.sock IPC (client of playos-init) */
    int                        compositor_sock_fd;
    struct wl_event_source    *ipc_source;
    struct wl_event_source    *ipc_reconnect_timer;
    int                        ipc_reconnect_delay_ms;

    /* Output info */
    /* S14 P2: per-second commit counters per role. A client that renders
     * continuously commits once per frame, so commits/s is a faithful
     * client-side FPS reading (measured without touching the client). */
    unsigned                  fps_commits_shell;
    unsigned                  fps_commits_game;
    unsigned                  fps_commits_overlay;
    double                    fps_window_start;   /* CLOCK_MONOTONIC seconds */
    /* Sprint 62: per-role commit-interval windows for dev PERF records
     * (index 0=shell, 1=game, 2=overlay); active only on dev images. */
    int                       perf_enabled;
    perf_window_t             perf_win[3];

    /* S14 P3: how the last second of frames reached the panel. "zero-copy"
     * means the output presented a client buffer without the renderer copying
     * it, i.e. the direct-scanout path (a plane took the buffer straight from
     * the client). This is the claim the perf baseline could not verify. */
    unsigned                  present_zero_copy;
    unsigned                  present_copied;

    /* Sprint 40: one state block per output (frame/present/destroy listeners,
     * scene output, background rect). wlroots owns the scene output and layout
     * entry via addons. */
    struct wl_list            outputs;           /* struct playos_output */

    /* Boot presentation: the first scanout is held back until the shell
     * commits its boot splash, so the splash (not the background rect) is the
     * first frame on the panel. boot_fallback_timer guarantees a frame even
     * if the shell never maps. */
    bool                      shell_first_frame_seen;
    bool                      boot_fallback_timeout;
    struct wl_event_source   *boot_fallback_timer;

    bool                      hdmi_mode_external;
    bool                      hdmi_mode_known;
    time_t                    hdmi_mode_mtime;

    int                       output_width;
    int                       output_height;
    int                       output_refresh_mhz;
    int                       output_scale_100;

    /* Signal listeners */
    struct wl_listener        new_output;
    struct wl_listener        new_xdg_surface;
    struct wl_listener        new_input;
};

void playos_compositor_init(struct playos_compositor *c, enum playos_backend backend);
int  playos_compositor_start(struct playos_compositor *c);
void playos_compositor_run(struct playos_compositor *c);
void playos_compositor_destroy(struct playos_compositor *c);

/* ── Trusted client tracking (S2-T4) ──────────────────── */
void playos_trusted_client_init(struct playos_compositor *c);
bool playos_trusted_client_claim(struct playos_compositor *c,
                                 struct wl_client *client,
                                 enum playos_trusted_role role);
bool playos_trusted_client_is_trusted(struct playos_compositor *c,
                                      struct wl_client *client);
void playos_trusted_shell_client_gone(struct wl_listener *listener, void *data);
void playos_trusted_overlay_client_gone(struct wl_listener *listener, void *data);
void playos_compositor_reclassify_toplevels(struct playos_compositor *c);

/* ── Trusted protocol (S5) ────────────────────────────── */
int  playos_manager_create(struct playos_compositor *c);

/* ── Overlay protocol (Sprint 7) ─────────────────────── */
int  playos_overlay_create(struct playos_compositor *c);
void playos_overlay_send_about_to_show(struct playos_compositor *c);
void playos_overlay_send_about_to_hide(struct playos_compositor *c);
void playos_overlay_send_output_info(struct playos_compositor *c);
/* Sprint 17 (v2): OSK show/hide, sent when a text request starts and ends. */
void playos_overlay_send_osk_show(struct playos_compositor *c,
                                  const char *prompt, uint32_t max_len,
                                  uint32_t masked);
void playos_overlay_send_osk_hide(struct playos_compositor *c);

/* ── Text entry / OSK broker (Sprint 17) ─────────────── */
int  playos_text_create(struct playos_compositor *c);
void playos_text_note_game_client(struct playos_compositor *c,
                                  struct wl_client *client);
void playos_text_cancel(struct playos_compositor *c);
/* Called by src/playos_manager.c when the overlay reports edit-buffer changes. */
void playos_text_overlay_changed(struct playos_compositor *c, const char *text);
void playos_text_overlay_commit(struct playos_compositor *c, const char *text);
void playos_text_overlay_cancel(struct playos_compositor *c);

/* ── Readiness signaling (S2-T7) ──────────────────────── */
void playos_readiness_signal(struct playos_compositor *c);

/* ── Foreground state machine (Sprint 7) ──────────────── */
void playos_state_init(struct playos_compositor *c);
void playos_state_refresh(struct playos_compositor *c);
void playos_state_transition(struct playos_compositor *c,
                             enum playos_foreground_state state);
void playos_state_handle_set_expected_game(struct playos_compositor *c,
                                           const char *launch_token,
                                           const char *game_id);
void playos_state_handle_clear_expected(struct playos_compositor *c);
void playos_state_handle_force_terminate(struct playos_compositor *c);
void playos_state_game_surface_ready(struct playos_compositor *c);
void playos_state_game_exited(struct playos_compositor *c, bool crashed);

/* ── compositor.sock IPC client (Sprint 7) ────────────── */
int  playos_compositor_ipc_start(struct playos_compositor *c);
void playos_compositor_ipc_stop(struct playos_compositor *c);
int  playos_compositor_ipc_send(struct playos_compositor *c,
                                const char *type,
                                const char *extra_json);

/* ── Overlay visibility manager (Sprint 7) ────────────── */
void playos_overlay_manager_show(struct playos_compositor *c);
void playos_overlay_manager_hide(struct playos_compositor *c);

/* ── System button intercept (Sprint 7) ───────────────── */
void playos_system_button_init(struct playos_compositor *c);

void playos_input_init(struct playos_compositor *c);
void playos_input_finish(struct playos_compositor *c);

#endif /* PLAYOS_COMPOSITOR_H */
