/*
 * playos-compositor/src/input.c — Sprint 17 T1: pointer + touch forwarding
 *
 * The compositor has always created a seat and a scene graph but forwarded no
 * pointer or touch input at all: its only seat listener was system_button.c's
 * keyboard intercept for the reserved buttons. This is the missing half, so a
 * tap on the panel or a USB mouse reaches the surface under the pointer.
 *
 * Design (Sprint 17 decisions):
 *
 *   - wlr_cursor aggregates pointer and touch, so there is one position and one
 *     hit-test path rather than two. Hit-testing walks the scene graph
 *     (wlr_scene_node_at), which visits trees topmost-first — that is what makes
 *     an on-screen-keyboard tap land on the overlay with no extra focus
 *     bookkeeping, since overlay > shell > game is already the scene order.
 *   - Touch coordinates arrive *normalised* (0..1) from wlr_cursor, so they are
 *     converted with wlr_cursor_absolute_to_layout_coords() before the hit-test.
 *     Pointer motion is already in layout coordinates.
 *   - Only the surface under the pointer receives events; a background client
 *     never does, which is the same boundary the foreground state machine
 *     enforces for the game.
 *   - Keyboard handling is untouched. system_button.c owns it and physical
 *     keyboard forwarding is a later sprint, so the seat's keyboard capability
 *     stays off.
 *
 * The seat's capabilities had never been set either, which meant clients saw an
 * empty seat and could not have received pointer or touch even if the events had
 * been forwarded. They are set here, when the first such device is attached.
 */

#include "compositor.h"

#include <stdbool.h>
#include <stdlib.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_input_device.h>
#include <wlr/types/wlr_pointer.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_touch.h>
#include <wlr/util/log.h>

/* Touch points we have forwarded. The seat owns delivery; this table exists so
 * motion and up can be expressed in the coordinates of the surface that took
 * the down event. */
#define PLAYOS_INPUT_TOUCH_MAX 16

struct playos_input {
    struct playos_compositor *c;
    struct wlr_cursor        *cursor;

    struct wl_listener        new_input;
    struct wl_listener        motion;
    struct wl_listener        motion_absolute;
    struct wl_listener        button;
    struct wl_listener        axis;
    struct wl_listener        frame;
    struct wl_listener        touch_down;
    struct wl_listener        touch_up;
    struct wl_listener        touch_motion;
    struct wl_listener        touch_cancel;
    struct wl_listener        touch_frame;

    struct {
        int32_t              id;
        struct wlr_surface  *surface;
        double               ox, oy;   /* surface's layout origin */
    } touch[PLAYOS_INPUT_TOUCH_MAX];
    int                       touch_count;
};


/* Topmost *scene surface* under a layout-space point, with surface-local
 * coordinates. Non-surface nodes are stepped over rather than accepted: the
 * background rect is appended to the scene root after the role trees, so it sits
 * on top in child order while being invisible, and accepting the topmost node of
 * any type made every tap miss (verified on the Ally: the probe returned
 * type=1=RECT at six different points, with the shell visible underneath). */
static struct wlr_scene_surface *
scene_surface_at(struct wlr_scene_node *node, double lx, double ly,
                 double *sx, double *sy)
{
    if (!node->enabled)
        return NULL;

    if (node->type == WLR_SCENE_NODE_TREE) {
        struct wlr_scene_tree *tree = wlr_scene_tree_from_node(node);
        struct wlr_scene_node *child;

        /* Topmost first: overlay beats shell beats game, which is the order the
         * role trees already rely on for rendering. */
        wl_list_for_each_reverse(child, &tree->children, link) {
            struct wlr_scene_surface *hit =
                scene_surface_at(child, lx - node->x, ly - node->y, sx, sy);

            if (hit)
                return hit;
        }
        return NULL;
    }

    if (node->type == WLR_SCENE_NODE_BUFFER) {
        struct wlr_scene_buffer *buffer = wlr_scene_buffer_from_node(node);
        struct wlr_scene_surface *scene_surface =
            wlr_scene_surface_try_from_buffer(buffer);

        /* A buffer without a scene surface is not something we can route input
         * to; keep looking underneath. */
        if (!scene_surface)
            return NULL;

        if (lx < node->x || ly < node->y ||
            lx >= node->x + buffer->dst_width ||
            ly >= node->y + buffer->dst_height)
            return NULL;

        *sx = lx - node->x;
        *sy = ly - node->y;
        return scene_surface;
    }

    /* Rects (the background) and anything else never occlude input. */
    return NULL;
}

static struct wlr_surface *
surface_at(struct playos_compositor *c, double lx, double ly,
           double *sx, double *sy)
{
    struct wlr_scene_surface *scene_surface =
        scene_surface_at(&c->scene->tree.node, lx, ly, sx, sy);

    return scene_surface ? scene_surface->surface : NULL;
}

/* Every pointer path ends here: send the position to whatever is under the
 * pointer, or drop focus if nothing is. */
static void
process_motion(struct playos_input *in, uint32_t time_msec)
{
    struct playos_compositor *c = in->c;
    double sx = 0.0, sy = 0.0;
    struct wlr_surface *surface =
        surface_at(c, in->cursor->x, in->cursor->y, &sx, &sy);

    if (!surface) {
        /* Leaving the last surface believing it is still hovered is worse than
         * telling it plainly. */
        wlr_seat_pointer_notify_clear_focus(c->seat);
        return;
    }

    wlr_seat_pointer_notify_enter(c->seat, surface, sx, sy);
    wlr_seat_pointer_notify_motion(c->seat, time_msec, sx, sy);
}

static void
handle_motion(struct wl_listener *listener, void *data)
{
    struct playos_input *in = wl_container_of(listener, in, motion);
    struct wlr_pointer_motion_event *event = data;

    wlr_cursor_move(in->cursor, &event->pointer->base,
                    event->delta_x, event->delta_y);
    process_motion(in, event->time_msec);
}

static void
handle_motion_absolute(struct wl_listener *listener, void *data)
{
    struct playos_input *in = wl_container_of(listener, in, motion_absolute);
    struct wlr_pointer_motion_absolute_event *event = data;

    wlr_cursor_warp_absolute(in->cursor, &event->pointer->base, event->x, event->y);
    process_motion(in, event->time_msec);
}

static void
handle_button(struct wl_listener *listener, void *data)
{
    struct playos_input *in = wl_container_of(listener, in, button);
    struct playos_compositor *c = in->c;
    struct wlr_pointer_button_event *event = data;

    /* Position first: a click belongs to whatever is under the pointer now. */
    process_motion(in, event->time_msec);
    wlr_seat_pointer_notify_button(c->seat, event->time_msec,
                                   event->button, event->state);

    /* Button events are user-driven and rare, so they are worth an INFO line —
     * they are also the evidence an automated run can assert on. */
    wlr_log(WLR_INFO, "playos-compositor: pointer button 0x%x %s at %.0f,%.0f",
            event->button,
            event->state == WL_POINTER_BUTTON_STATE_PRESSED ? "down" : "up",
            in->cursor->x, in->cursor->y);
}

static void
handle_axis(struct wl_listener *listener, void *data)
{
    struct playos_input *in = wl_container_of(listener, in, axis);
    struct wlr_pointer_axis_event *event = data;

    wlr_seat_pointer_notify_axis(in->c->seat, event->time_msec, event->orientation,
                                 event->delta, event->delta_discrete, event->source,
                                 event->relative_direction);
}

static void
handle_frame(struct wl_listener *listener, void *data)
{
    struct playos_input *in = wl_container_of(listener, in, frame);

    (void)data;
    wlr_seat_pointer_notify_frame(in->c->seat);
}

/* ── Touch ──────────────────────────────────────────────────────────────── */

static int
touch_slot(struct playos_input *in, int32_t id, bool create)
{
    for (int i = 0; i < in->touch_count; i++)
        if (in->touch[i].id == id)
            return i;

    if (!create || in->touch_count >= PLAYOS_INPUT_TOUCH_MAX)
        return -1;

    in->touch[in->touch_count].id      = id;
    in->touch[in->touch_count].surface = NULL;
    return in->touch_count++;
}

static void
touch_forget(struct playos_input *in, int32_t id)
{
    int slot = touch_slot(in, id, false);

    if (slot < 0)
        return;

    in->touch[slot] = in->touch[in->touch_count - 1];
    in->touch_count--;
}

static void
handle_touch_down(struct wl_listener *listener, void *data)
{
    struct playos_input *in = wl_container_of(listener, in, touch_down);
    struct playos_compositor *c = in->c;
    struct wlr_touch_down_event *event = data;
    double lx = 0.0, ly = 0.0, sx = 0.0, sy = 0.0;
    struct wlr_surface *surface;

    wlr_cursor_absolute_to_layout_coords(in->cursor, &event->touch->base,
                                         event->x, event->y, &lx, &ly);

    surface = surface_at(c, lx, ly, &sx, &sy);
    if (!surface) {
        wlr_log(WLR_INFO, "playos-compositor: touch %d down at %.0f,%.0f — "
                "no surface there", event->touch_id, lx, ly);
        return;
    }

    wlr_seat_touch_notify_down(c->seat, surface, event->time_msec,
                               event->touch_id, sx, sy);
    wlr_seat_touch_notify_frame(c->seat);

    int slot = touch_slot(in, event->touch_id, true);
    if (slot >= 0) {
        in->touch[slot].surface = surface;
        in->touch[slot].ox      = lx - sx;
        in->touch[slot].oy      = ly - sy;
    }

    wlr_log(WLR_INFO, "playos-compositor: touch %d down at %.0f,%.0f "
            "(surface %.0f,%.0f)", event->touch_id, lx, ly, sx, sy);
}

static void
handle_touch_motion(struct wl_listener *listener, void *data)
{
    struct playos_input *in = wl_container_of(listener, in, touch_motion);
    struct wlr_touch_motion_event *event = data;
    double lx = 0.0, ly = 0.0;
    int slot = touch_slot(in, event->touch_id, false);

    if (slot < 0)
        return;                       /* a point we never forwarded */

    wlr_cursor_absolute_to_layout_coords(in->cursor, &event->touch->base,
                                         event->x, event->y, &lx, &ly);

    wlr_seat_touch_notify_motion(in->c->seat, event->time_msec, event->touch_id,
                                 lx - in->touch[slot].ox, ly - in->touch[slot].oy);
    wlr_seat_touch_notify_frame(in->c->seat);
}

static void
handle_touch_up(struct wl_listener *listener, void *data)
{
    struct playos_input *in = wl_container_of(listener, in, touch_up);
    struct wlr_touch_up_event *event = data;

    if (touch_slot(in, event->touch_id, false) < 0)
        return;

    wlr_seat_touch_notify_up(in->c->seat, event->time_msec, event->touch_id);
    wlr_seat_touch_notify_frame(in->c->seat);
    touch_forget(in, event->touch_id);

    wlr_log(WLR_INFO, "playos-compositor: touch %d up", event->touch_id);
}

static void
handle_touch_cancel(struct wl_listener *listener, void *data)
{
    struct playos_input *in = wl_container_of(listener, in, touch_cancel);
    struct wlr_touch_cancel_event *event = data;

    /* The device withdrew its points (removed, or the hardware cancelled the
     * gesture). wlr_seat_touch_notify_cancel() is per seat *client* — the way a
     * compositor tells one client its touches are gone — so the device-side
     * cancel is expressed here as an up for every point we forwarded, which is
     * the client-visible equivalent and stops a client waiting on a point that
     * will never move again.
     *
     * The table does not record which device a point came from: the Ally has a
     * single touch panel, so "all points" and "this device's points" are the
     * same set. A second touch device would need the device recorded here. */
    for (int i = 0; i < in->touch_count; i++)
        wlr_seat_touch_notify_up(in->c->seat, event->time_msec, in->touch[i].id);

    if (in->touch_count > 0)
        wlr_seat_touch_notify_frame(in->c->seat);

    in->touch_count = 0;

    wlr_log(WLR_INFO, "playos-compositor: touch cancelled (%s)",
            event->touch && event->touch->base.name ? event->touch->base.name : "?");
}

static void
handle_touch_frame(struct wl_listener *listener, void *data)
{
    struct playos_input *in = wl_container_of(listener, in, touch_frame);

    (void)data;
    wlr_seat_touch_notify_frame(in->c->seat);
}

/* ── Device attach ─────────────────────────────────────────────────────── */

static void
handle_new_input(struct wl_listener *listener, void *data)
{
    struct playos_input *in = wl_container_of(listener, in, new_input);
    struct playos_compositor *c = in->c;
    struct wlr_input_device *device = data;

    /* Keyboards belong to system_button.c, which consumes the reserved buttons
     * at the seat layer. Attaching one to the cursor would be harmless, but the
     * keyboard capability stays off either way. */
    if (device->type != WLR_INPUT_DEVICE_POINTER &&
        device->type != WLR_INPUT_DEVICE_TOUCH)
        return;

    wlr_cursor_attach_input_device(in->cursor, device);

    /* Not advertised before this: clients saw an empty seat. */
    wlr_seat_set_capabilities(c->seat,
                              WL_SEAT_CAPABILITY_POINTER |
                              WL_SEAT_CAPABILITY_TOUCH);

    wlr_log(WLR_INFO, "playos-compositor: %s '%s' attached to the cursor",
            device->type == WLR_INPUT_DEVICE_TOUCH ? "touch" : "pointer",
            device->name ? device->name : "(unnamed)");
}

/* ── Lifecycle ─────────────────────────────────────────────────────────── */

void
playos_input_init(struct playos_compositor *c)
{
    struct playos_input *in;

    if (!c->backend || !c->seat || !c->scene)
        return;

    in = calloc(1, sizeof(*in));
    if (!in) {
        wlr_log(WLR_ERROR, "playos-compositor: out of memory creating the cursor");
        return;
    }
    in->c = c;

    in->cursor = wlr_cursor_create();
    if (!in->cursor) {
        wlr_log(WLR_ERROR, "playos-compositor: failed to create the cursor");
        free(in);
        return;
    }
    wlr_cursor_attach_output_layout(in->cursor, c->output_layout);

    in->motion.notify          = handle_motion;
    in->motion_absolute.notify = handle_motion_absolute;
    in->button.notify          = handle_button;
    in->axis.notify            = handle_axis;
    in->frame.notify           = handle_frame;
    in->touch_down.notify      = handle_touch_down;
    in->touch_up.notify        = handle_touch_up;
    in->touch_motion.notify    = handle_touch_motion;
    in->touch_cancel.notify    = handle_touch_cancel;
    in->touch_frame.notify     = handle_touch_frame;

    wl_signal_add(&in->cursor->events.motion,           &in->motion);
    wl_signal_add(&in->cursor->events.motion_absolute,  &in->motion_absolute);
    wl_signal_add(&in->cursor->events.button,           &in->button);
    wl_signal_add(&in->cursor->events.axis,             &in->axis);
    wl_signal_add(&in->cursor->events.frame,            &in->frame);
    wl_signal_add(&in->cursor->events.touch_down,       &in->touch_down);
    wl_signal_add(&in->cursor->events.touch_up,         &in->touch_up);
    wl_signal_add(&in->cursor->events.touch_motion,     &in->touch_motion);
    wl_signal_add(&in->cursor->events.touch_cancel,     &in->touch_cancel);
    wl_signal_add(&in->cursor->events.touch_frame,      &in->touch_frame);

    /* Registered before wlr_backend_start(), like system_button_init, so no
     * device present at start-up is missed. */
    in->new_input.notify = handle_new_input;
    wl_signal_add(&c->backend->events.new_input, &in->new_input);

    c->input = in;

    wlr_log(WLR_INFO, "playos-compositor: pointer/touch forwarding enabled");
}

void
playos_input_finish(struct playos_compositor *c)
{
    struct playos_input *in = c->input;

    if (!in)
        return;

    /* wlroots 0.20 asserts that signal listener lists are empty when objects are
     * freed, so every listener added above is removed here. */
    wl_list_remove(&in->new_input.link);
    wl_list_remove(&in->motion.link);
    wl_list_remove(&in->motion_absolute.link);
    wl_list_remove(&in->button.link);
    wl_list_remove(&in->axis.link);
    wl_list_remove(&in->frame.link);
    wl_list_remove(&in->touch_down.link);
    wl_list_remove(&in->touch_up.link);
    wl_list_remove(&in->touch_motion.link);
    wl_list_remove(&in->touch_cancel.link);
    wl_list_remove(&in->touch_frame.link);

    wlr_cursor_destroy(in->cursor);
    free(in);
    c->input = NULL;
}
