/*
 * playos-compositor/src/text_input.c — Sprint 17 OSK text-entry broker
 *
 * The compositor is the focus authority, so it brokers text entry: a client
 * asks for text over the playos_text_v1 global, the compositor raises the
 * overlay's on-screen keyboard (playos_overlay_v1 osk_show), and the overlay's
 * edit-buffer updates are relayed back to the requester and nowhere else.
 * playos-init is deliberately not in this path (see runtime-ipc.md).
 *
 * Trust: any client may bind playos_text_v1 (a game needs it), but a request is
 * accepted only when the connection's pid matches the foreground game or the
 * shell. The pid comes from the Wayland connection (wl_client_get_credentials)
 * and cannot be forged by the client.
 */

#include "compositor.h"
#include "playos-v1-protocol.h"

#include <stdlib.h>
#include <wayland-server-core.h>
#include <wlr/util/log.h>

struct playos_text_bound {
    struct playos_compositor *c;
    struct wl_client         *client;
    struct wl_resource       *resource;
    struct wl_list            link;   /* c->text_resources */
};

/* ── Helpers ────────────────────────────────────────────────────────── */

static pid_t
client_pid(struct wl_client *client)
{
    pid_t pid = 0;
    uid_t uid = 0;
    gid_t gid = 0;
    wl_client_get_credentials(client, &pid, &uid, &gid);
    return pid;
}

/* Only the foreground client may hold the keyboard. Games are matched by pid
 * because libplayos binds playos_text_v1 on the game's own connection; the
 * shell is matched by the pid captured when it registered. */
static bool
may_request(struct playos_compositor *c, struct wl_client *client)
{
    pid_t pid = client_pid(client);
    if (pid <= 0)
        return false;

    switch (c->fg_state) {
    case PLAYOS_FG_SHELL_FOREGROUND:
        return c->shell_pid > 0 && pid == c->shell_pid;
    case PLAYOS_FG_GAME_FOREGROUND:
    case PLAYOS_FG_PLAYOS_UI_FOREGROUND_WITH_GAME_BACKGROUND:
        return c->game_pid > 0 && pid == c->game_pid;
    default:
        return false;
    }
}

/* ── playos_text_v1 requests ────────────────────────────────────────── */

static void
text_request_text(struct wl_client *client, struct wl_resource *resource,
                  const char *prompt, uint32_t max_len, uint32_t masked)
{
    struct playos_text_bound *bound = wl_resource_get_user_data(resource);
    struct playos_compositor *c = bound->c;

    if (!may_request(c, client)) {
        pid_t pid = client_pid(client);
        wlr_log(WLR_INFO,
                "playos_text: request refused (pid %d is not the foreground client)",
                (int)pid);
        /* Answer so a well-behaved client does not wait forever. */
        playos_text_v1_send_cancelled(resource);
        return;
    }

    /* One keyboard at a time: a new request replaces any in flight. */
    if (c->text_requester && c->text_requester != resource)
        playos_text_v1_send_cancelled(c->text_requester);

    c->text_requester = resource;

    wlr_log(WLR_INFO, "playos_text: OSK requested (max_len=%u masked=%u)",
            max_len, masked);

    /* osk_show first so the overlay is already in keyboard mode when
     * about_to_show arrives and maps it. */
    playos_overlay_send_osk_show(c, prompt ? prompt : "", max_len, masked);
    playos_overlay_manager_show(c);
}

static void
text_dismiss(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    struct playos_text_bound *bound = wl_resource_get_user_data(resource);
    struct playos_compositor *c = bound->c;

    if (c->text_requester != resource)
        return;

    wlr_log(WLR_INFO, "playos_text: requester dismissed the OSK");
    c->text_requester = NULL;
    playos_text_v1_send_cancelled(resource);
    playos_overlay_send_osk_hide(c);
    playos_overlay_manager_hide(c);
}

static const struct playos_text_v1_interface text_implementation = {
    .request_text = text_request_text,
    .dismiss      = text_dismiss,
};

/* ── Binding lifecycle ──────────────────────────────────────────────── */

static void
text_resource_destroy(struct wl_resource *resource)
{
    struct playos_text_bound *bound = wl_resource_get_user_data(resource);
    if (!bound)
        return;

    struct playos_compositor *c = bound->c;

    /* The requester went away mid-request: lower the OSK so the overlay is not
     * left up with nobody to deliver to. */
    if (c->text_requester == resource) {
        c->text_requester = NULL;
        playos_overlay_send_osk_hide(c);
        playos_overlay_manager_hide(c);
    }

    wl_list_remove(&bound->link);
    free(bound);
}

static void
text_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    struct playos_compositor *c = data;

    struct playos_text_bound *bound = calloc(1, sizeof(*bound));
    if (!bound) {
        wl_client_post_no_memory(client);
        return;
    }

    struct wl_resource *resource =
        wl_resource_create(client, &playos_text_v1_interface, version, id);
    if (!resource) {
        free(bound);
        wl_client_post_no_memory(client);
        return;
    }

    bound->c        = c;
    bound->client   = client;
    bound->resource = resource;
    wl_list_insert(&c->text_resources, &bound->link);

    wl_resource_set_implementation(resource, &text_implementation, bound,
                                   text_resource_destroy);
}

int
playos_text_create(struct playos_compositor *c)
{
    struct wl_global *global = wl_global_create(
        c->display, &playos_text_v1_interface, 1, c, text_bind);

    if (!global) {
        wlr_log(WLR_ERROR, "playos_text: failed to create global");
        return -1;
    }

    wlr_log(WLR_INFO, "playos_text: global created");
    return 0;
}

/* ── Public entry points ────────────────────────────────────────────── */

void
playos_text_note_game_client(struct playos_compositor *c,
                             struct wl_client *client)
{
    c->game_pid = client_pid(client);
}

void
playos_text_cancel(struct playos_compositor *c)
{
    if (c->text_requester)
        playos_text_v1_send_cancelled(c->text_requester);
    c->text_requester = NULL;

    playos_overlay_send_osk_hide(c);
    playos_overlay_manager_hide(c);
}

void
playos_text_overlay_changed(struct playos_compositor *c, const char *text)
{
    if (c->text_requester)
        playos_text_v1_send_changed(c->text_requester, text ? text : "");
}

void
playos_text_overlay_commit(struct playos_compositor *c, const char *text)
{
    if (c->text_requester)
        playos_text_v1_send_committed(c->text_requester, text ? text : "");
    c->text_requester = NULL;

    playos_overlay_send_osk_hide(c);
    playos_overlay_manager_hide(c);
}

void
playos_text_overlay_cancel(struct playos_compositor *c)
{
    playos_text_cancel(c);
}
