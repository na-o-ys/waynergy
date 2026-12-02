#include "wayland.h"
#include <stdbool.h>
#include "log.h"
#include "fdio_full.h"
#include "config.h"
#include <xkbcommon/xkbcommon.h>
#include <spawn.h>
#include <ctype.h>
#include <math.h>
#include <strings.h>

extern char **environ;

struct state_wlr {
	struct zwlr_virtual_pointer_v1 *pointer;
	int wheel_mult;
	double wheel_scale;
	/* timestamp (ms) of the last sub-notch wheel delta, or 0 */
	uint32_t smooth_ts;
	enum { WHEEL_SMOOTH_AUTO, WHEEL_SMOOTH_ALWAYS, WHEEL_SMOOTH_NEVER } smooth_mode;
	struct zwp_virtual_keyboard_v1 *keyboard;
};

/* create a layout file descriptor */
static bool key_map(struct wlInput *input, char *keymap_str)
{
	logDbg("Setting virtual keymap");
	struct state_wlr *wlr = input->state;
	int fd;
	if ((fd = osGetAnonFd()) == -1) {
		return false;
	}
	size_t keymap_size = strlen(keymap_str) + 1;
	if (!write_full(fd, keymap_str, keymap_size, 0)) {
		return false;
	}
	zwp_virtual_keyboard_v1_keymap(wlr->keyboard, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, keymap_size);
	return true;
}

static void key(struct wlInput *input, int key, int state)
{
	struct state_wlr *wlr = input->state;
	xkb_mod_mask_t depressed = xkb_state_serialize_mods(input->xkb_state, XKB_STATE_MODS_DEPRESSED);
	xkb_mod_mask_t latched = xkb_state_serialize_mods(input->xkb_state, XKB_STATE_MODS_LATCHED);
	xkb_mod_mask_t locked = xkb_state_serialize_mods(input->xkb_state, XKB_STATE_MODS_LOCKED);
	xkb_layout_index_t group = xkb_state_serialize_layout(input->xkb_state, XKB_STATE_LAYOUT_EFFECTIVE);
	zwp_virtual_keyboard_v1_key(wlr->keyboard, wlTS(input->wl_ctx), key - 8, state);
	zwp_virtual_keyboard_v1_modifiers(wlr->keyboard, depressed, latched, locked, group);
	wlDisplayFlush(input->wl_ctx);
}

static void mouse_rel_motion(struct wlInput *input, int dx, int dy)
{
	struct state_wlr *wlr = input->state;
	zwlr_virtual_pointer_v1_motion(wlr->pointer, wlTS(input->wl_ctx), wl_fixed_from_int(dx), wl_fixed_from_int(dy));
	zwlr_virtual_pointer_v1_frame(wlr->pointer);
	wlDisplayFlush(input->wl_ctx);
}
static void mouse_motion(struct wlInput *input, int x, int y)
{
	struct state_wlr *wlr = input->state;
	zwlr_virtual_pointer_v1_motion_absolute(wlr->pointer, wlTS(input->wl_ctx), x, y, input->wl_ctx->width, input->wl_ctx->height);
	zwlr_virtual_pointer_v1_frame(wlr->pointer);
	wlDisplayFlush(input->wl_ctx);
}
static void mouse_button(struct wlInput *input, int button, int state)
{
	struct state_wlr *wlr = input->state;
	zwlr_virtual_pointer_v1_button(wlr->pointer, wlTS(input->wl_ctx), button, state);
	zwlr_virtual_pointer_v1_frame(wlr->pointer);
	wlDisplayFlush(input->wl_ctx);
}
/* The synergy/deskflow protocol (DMWM) sends wheel deltas as signed 16-bit
 * values where one wheel notch is 120 and positive means up/right. Mice send
 * multiples of 120; macOS trackpads (and other high-resolution devices) send
 * small, frequent deltas.
 *
 * Wayland axis values are in surface-local pixel-ish units, positive meaning
 * down/right, and wlroots has historically used 15 per notch.
 *
 * Deltas that are a multiple of 120 are sent exactly as before: a wheel
 * source with a discrete step, so ordinary mouse wheels behave unchanged.
 * Anything else switches to a continuous axis source carrying only a value
 * proportional to the delta, and no discrete step. Clients (GTK/Firefox,
 * Chromium, Qt) treat continuous/finger sources as precise pixel scrolling,
 * whereas for wheel sources they prefer the discrete/value120 information and
 * would scroll a full notch at a time. Continuous is used rather than finger
 * because the server already applies momentum; finger sources make clients
 * expect axis_stop and add their own kinetic scrolling or gestures.
 *
 * Once a sub-notch delta is seen, we stay in continuous mode for a short while
 * so a fast trackpad swipe that happens to produce an exact multiple of 120
 * does not jump by a discrete step. */
#define WHEEL_NOTCH 120
#define WHEEL_NOTCH_PX 15.0
#define WHEEL_SMOOTH_HOLD_MS 1000

static void wheel_axis(struct wlInput *input, uint32_t ts, uint32_t axis, int delta, bool smooth)
{
	struct state_wlr *wlr = input->state;
	if (!delta)
		return;
	if (smooth) {
		/* wheel_mult only contributes its sign here, for users
		 * who used a negative value to invert scrolling */
		double px = -(double)delta / WHEEL_NOTCH * WHEEL_NOTCH_PX * wlr->wheel_scale;
		if (wlr->wheel_mult < 0)
			px = -px;
		zwlr_virtual_pointer_v1_axis(wlr->pointer, ts, axis, wl_fixed_from_double(px));
	} else {
		int steps = delta / WHEEL_NOTCH;
		zwlr_virtual_pointer_v1_axis_discrete(wlr->pointer, ts, axis,
				wl_fixed_from_double(-steps * WHEEL_NOTCH_PX * wlr->wheel_scale),
				-steps * wlr->wheel_mult);
	}
}

static void mouse_wheel(struct wlInput *input, signed short dx, signed short dy)
{
	struct state_wlr *wlr = input->state;
	uint32_t ts = wlTS(input->wl_ctx);
	bool smooth;

	logDbg("Mouse wheel: dx %d, dy %d", dx, dy);
	if (!dx && !dy)
		return;
	switch (wlr->smooth_mode) {
	case WHEEL_SMOOTH_ALWAYS:
		smooth = true;
		break;
	case WHEEL_SMOOTH_NEVER:
		smooth = false;
		break;
	default:
		if ((dx % WHEEL_NOTCH) || (dy % WHEEL_NOTCH)) {
			wlr->smooth_ts = ts ? ts : 1;
		}
		smooth = wlr->smooth_ts && (ts - wlr->smooth_ts) < WHEEL_SMOOTH_HOLD_MS;
		if (!smooth)
			wlr->smooth_ts = 0;
		break;
	}

	zwlr_virtual_pointer_v1_axis_source(wlr->pointer, smooth ?
			WL_POINTER_AXIS_SOURCE_CONTINUOUS : WL_POINTER_AXIS_SOURCE_WHEEL);
	wheel_axis(input, ts, WL_POINTER_AXIS_HORIZONTAL_SCROLL, dx, smooth);
	wheel_axis(input, ts, WL_POINTER_AXIS_VERTICAL_SCROLL, dy, smooth);
	zwlr_virtual_pointer_v1_frame(wlr->pointer);
	wlDisplayFlush(input->wl_ctx);
}

bool wlInputInitWlr(struct wlContext *ctx)
{
	int wheel_mult_default;
	char *smooth_str;
	struct state_wlr *wlr;
	if (!(ctx->pointer_manager && ctx->keyboard_manager)) {
		return false;
	}
	wlr = xmalloc(sizeof(*wlr));
	wlr->pointer = zwlr_virtual_pointer_manager_v1_create_virtual_pointer(ctx->pointer_manager, ctx->seat);

	wlr->keyboard = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(ctx->keyboard_manager, ctx->seat);
	/* some wlroots versions behaved weirdly with discrete inputs,
	 * accumulating them and only issuing a client event when they've reached
	 * 120. This seems to have been fixed in v0.16.0, so the detection
	 * logic shouldn't be needed anymore, but we'll leave it configurable
	 * just in case */
	wheel_mult_default = 1;
	wlr->wheel_mult = configTryLong("wlr/wheel_mult", wheel_mult_default);
	logDbg("Using wheel_mult value of %d", wlr->wheel_mult);
	wlr->wheel_scale = configTryDouble("wlr/wheel_scale", 1.0);
	if (!isfinite(wlr->wheel_scale) || wlr->wheel_scale <= 0) {
		logWarn("Invalid wlr/wheel_scale, using 1.0");
		wlr->wheel_scale = 1.0;
	}
	logDbg("Using wheel_scale value of %f", wlr->wheel_scale);
	wlr->smooth_ts = 0;
	smooth_str = configTryString("wlr/wheel_smooth", "auto");
	if (!strcasecmp(smooth_str, "always")) {
		wlr->smooth_mode = WHEEL_SMOOTH_ALWAYS;
	} else if (!strcasecmp(smooth_str, "never")) {
		wlr->smooth_mode = WHEEL_SMOOTH_NEVER;
	} else {
		if (strcasecmp(smooth_str, "auto"))
			logWarn("Invalid wlr/wheel_smooth '%s', using auto", smooth_str);
		wlr->smooth_mode = WHEEL_SMOOTH_AUTO;
	}
	logDbg("Using wheel_smooth mode %s", smooth_str);
	free(smooth_str);
	ctx->input = (struct wlInput) {
		.state = wlr,
		.wl_ctx = ctx,
		.mouse_rel_motion = mouse_rel_motion,
		.mouse_motion = mouse_motion,
		.mouse_button = mouse_button,
		.mouse_wheel = mouse_wheel,
		.key = key,
		.key_map = key_map,
	};
	wlLoadButtonMap(ctx);
	logInfo("Using wlroots virtual input protocols");
	return true;
}

