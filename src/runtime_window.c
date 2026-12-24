/*
	Window syscalls: one window showing a framebuffer of 0xRRGGBB ints,
	scaled up, and the keyboard and mouse events it receives.

	The window is an X11 window. libX11 is loaded with dlopen when a
	program opens a window, so neither the chip binaries nor native
	executables depend on it, and building needs no X11 headers: the
	few Xlib declarations used are below, from the X11 ABI, which has not
	changed in decades. On a Wayland desktop the window opens through
	XWayland.
*/

#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "runtime.h"

/* X11/Xlib.h, X11/Xutil.h, X11/X.h */
typedef struct x_display_t x_display_t;
typedef struct x_gc_t      x_gc_t;
typedef unsigned long      x_id_t;

typedef struct x_visual_t {
	void          *ext_data;
	unsigned long  visual_id;
	int            class;
	unsigned long  red_mask, green_mask, blue_mask;
	int            bits_per_rgb, map_entries;
} x_visual_t;

/* the start of XImage, the rest is Xlib's */
typedef struct x_image_t {
	int   width, height, xoffset, format;
	char *data;
	int   byte_order, bitmap_unit, bitmap_bit_order, bitmap_pad;
	int   depth, bytes_per_line, bits_per_pixel;
} x_image_t;

typedef struct x_key_event_t {
	int            type;
	unsigned long  serial;
	int            send_event;
	x_display_t   *display;
	x_id_t         window, root, subwindow;
	unsigned long  time;
	int            x, y, x_root, y_root;
	unsigned int   state, keycode;
	int            same_screen;
} x_key_event_t;

/* XButtonEvent and XMotionEvent */
typedef struct x_button_event_t {
	int            type;
	unsigned long  serial;
	int            send_event;
	x_display_t   *display;
	x_id_t         window, root, subwindow;
	unsigned long  time;
	int            x, y, x_root, y_root;
	unsigned int   state, button;
	int            same_screen;
} x_button_event_t;

typedef struct x_motion_event_t {
	int            type;
	unsigned long  serial;
	int            send_event;
	x_display_t   *display;
	x_id_t         window, root, subwindow;
	unsigned long  time;
	int            x, y, x_root, y_root;
	unsigned int   state;
	char           is_hint;
	int            same_screen;
} x_motion_event_t;

typedef struct x_color_t {
	unsigned long  pixel;
	unsigned short red, green, blue;
	char           flags, pad;
} x_color_t;

typedef struct x_client_message_event_t {
	int            type;
	unsigned long  serial;
	int            send_event;
	x_display_t   *display;
	x_id_t         window;
	x_id_t         message_type;
	int            format;
	long           data[5];
} x_client_message_event_t;

typedef struct x_focus_change_event_t {
	int            type;
	unsigned long  serial;
	int            send_event;
	x_display_t   *display;
	x_id_t         window;
	int            mode;
	int            detail;
} x_focus_change_event_t;

typedef union x_event_t {
	int                       type;
	x_key_event_t             key;
	x_button_event_t          button;
	x_motion_event_t          motion;
	x_focus_change_event_t    focus;
	x_client_message_event_t  client;
	long                      pad[24];
} x_event_t;

typedef struct x_size_hints_t {
	long  flags;
	int   x, y, width, height;
	int   min_width, min_height, max_width, max_height;
	int   width_inc, height_inc;
	int   min_aspect[2], max_aspect[2];
	int   base_width, base_height, win_gravity;
} x_size_hints_t;

enum {
	X_KEY_PRESS        = 2,
	X_KEY_RELEASE      = 3,
	X_BUTTON_PRESS     = 4,
	X_BUTTON_RELEASE   = 5,
	X_MOTION_NOTIFY    = 6,
	X_ENTER_NOTIFY     = 7,
	X_FOCUS_IN         = 9,
	X_FOCUS_OUT        = 10,
	X_EXPOSE           = 12,
	X_CLIENT_MESSAGE   = 33,

	X_KEY_PRESS_MASK   = 1 << 0,
	X_KEY_RELEASE_MASK = 1 << 1,
	X_BUTTON_MASKS     = 1 << 2 | 1 << 3,   /* ButtonPressMask, ButtonReleaseMask */
	X_ENTER_MASK       = 1 << 4,
	X_MOTION_MASK      = 1 << 6,
	X_EXPOSURE_MASK    = 1 << 15,
	X_FOCUS_MASK       = 1 << 21,

	X_NOTIFY_GRAB      = 1,
	X_NOTIFY_UNGRAB    = 2,
	X_NOTIFY_INFERIOR  = 2,
	X_NOTIFY_POINTER   = 5,

	X_GRAB_MODE_ASYNC  = 1,
	X_GRAB_SUCCESS     = 0,

	X_Z_PIXMAP         = 2,
	X_LSB_FIRST        = 0,
	X_MIN_SIZE         = 1 << 4,
	X_MAX_SIZE         = 1 << 5
};

/* the Xlib functions, looked up in libX11 */
#define X_FUNCTIONS \
	X_FUNCTION(x_display_t *, XOpenDisplay, (const char *)) \
	X_FUNCTION(int, XDefaultScreen, (x_display_t *)) \
	X_FUNCTION(x_id_t, XRootWindow, (x_display_t *, int)) \
	X_FUNCTION(x_visual_t *, XDefaultVisual, (x_display_t *, int)) \
	X_FUNCTION(int, XDefaultDepth, (x_display_t *, int)) \
	X_FUNCTION(unsigned long, XBlackPixel, (x_display_t *, int)) \
	X_FUNCTION(x_gc_t *, XDefaultGC, (x_display_t *, int)) \
	X_FUNCTION(x_id_t, XCreateSimpleWindow, (x_display_t *, x_id_t, int, int, unsigned, unsigned, unsigned, unsigned long, unsigned long)) \
	X_FUNCTION(int, XStoreName, (x_display_t *, x_id_t, const char *)) \
	X_FUNCTION(int, XSelectInput, (x_display_t *, x_id_t, long)) \
	X_FUNCTION(void, XSetWMNormalHints, (x_display_t *, x_id_t, x_size_hints_t *)) \
	X_FUNCTION(x_id_t, XInternAtom, (x_display_t *, const char *, int)) \
	X_FUNCTION(int, XSetWMProtocols, (x_display_t *, x_id_t, x_id_t *, int)) \
	X_FUNCTION(int, XMapWindow, (x_display_t *, x_id_t)) \
	X_FUNCTION(x_image_t *, XCreateImage, (x_display_t *, x_visual_t *, unsigned, int, int, char *, unsigned, unsigned, int, int)) \
	X_FUNCTION(int, XPutImage, (x_display_t *, x_id_t, x_gc_t *, x_image_t *, int, int, int, int, unsigned, unsigned)) \
	X_FUNCTION(int, XPending, (x_display_t *)) \
	X_FUNCTION(int, XNextEvent, (x_display_t *, x_event_t *)) \
	X_FUNCTION(unsigned long, XLookupKeysym, (x_key_event_t *, int)) \
	X_FUNCTION(int, XSync, (x_display_t *, int)) \
	X_FUNCTION(int, XkbSetDetectableAutoRepeat, (x_display_t *, int, int *)) \
	X_FUNCTION(int, XGrabPointer, (x_display_t *, x_id_t, int, unsigned, int, int, x_id_t, x_id_t, unsigned long)) \
	X_FUNCTION(int, XUngrabPointer, (x_display_t *, unsigned long)) \
	X_FUNCTION(int, XWarpPointer, (x_display_t *, x_id_t, x_id_t, int, int, unsigned, unsigned, int, int)) \
	X_FUNCTION(x_id_t, XCreateBitmapFromData, (x_display_t *, x_id_t, const char *, unsigned, unsigned)) \
	X_FUNCTION(x_id_t, XCreatePixmapCursor, (x_display_t *, x_id_t, x_id_t, x_color_t *, x_color_t *, unsigned, unsigned)) \
	X_FUNCTION(int, XFreePixmap, (x_display_t *, x_id_t)) \
	X_FUNCTION(int, XDestroyWindow, (x_display_t *, x_id_t)) \
	X_FUNCTION(int, XCloseDisplay, (x_display_t *))

#define X_FUNCTION(type, name, params) static type (*x_##name) params;
X_FUNCTIONS
#undef X_FUNCTION

static x_display_t *display;
static x_id_t       window;
static x_gc_t      *gc;
static x_image_t   *image;
static int          width, height, scale;
static x_id_t       delete_atom;
static int          shifts[3], bits[3];     /* red, green and blue in a pixel of the window's visual */

/* the pointer, in window pixels, and how far it moved since window_mouse last asked */
static int          pointer_known, pointer_x, pointer_y;
static int64_t      motion_x, motion_y;
/*
	While the program grabs the mouse, the pointer is hidden, kept in the
	window and moved back to the middle after it moves, so it never stops at
	an edge. Events still queued from before a warp are relative to where it
	was: warping counts down the events to wait for the one the warp makes.
*/
static int          grab_wanted, grabbed, warping;
static x_id_t       invisible_cursor;

/* key codes of SYS_WINDOW_EVENT, matching libchip/Window.chip */
enum {
	KEY_BACKSPACE = 8, KEY_TAB = 9, KEY_ENTER = 10, KEY_ESCAPE = 27, KEY_SPACE = 32,
	KEY_UP = 256, KEY_DOWN, KEY_LEFT, KEY_RIGHT,
	KEY_SHIFT, KEY_CONTROL, KEY_ALT,
	KEY_INSERT, KEY_DELETE, KEY_HOME, KEY_END, KEY_PAGE_UP, KEY_PAGE_DOWN,
	KEY_F1 = 270,
	KEY_KEYPAD_0 = 290,
	EVENT_CLOSE = 512, EVENT_FOCUS_IN, EVENT_FOCUS_OUT,
	MOUSE_LEFT = 520, MOUSE_MIDDLE, MOUSE_RIGHT, WHEEL_UP, WHEEL_DOWN
};

static void result(slot_t *args, int64_t value) {
	args[0].i      = value;
	args[0].is_ref = 0;
}

static int load_x11(void) {
	void *library = dlopen("libX11.so.6", RTLD_NOW | RTLD_LOCAL);
	if(!library) {
		library = dlopen("libX11.so", RTLD_NOW | RTLD_LOCAL);
	}
	if(!library) {
		dprintf(2, "chip: cannot open a window: libX11.so.6 is not installed\n");
		return 0;
	}
#define X_FUNCTION(type, name, params) \
	if(!(x_##name = (type (*) params)dlsym(library, #name))) { \
		dprintf(2, "chip: cannot open a window: libX11 has no %s\n", #name); \
		return 0; \
	}
	X_FUNCTIONS
#undef X_FUNCTION
	return 1;
}

static void channel(unsigned long mask, int index) {
	shifts[index] = 0;
	bits[index]   = 0;
	while(mask && !(mask & 1)) {
		mask >>= 1;
		shifts[index]++;
	}
	while(mask & 1) {
		mask >>= 1;
		bits[index]++;
	}
}

/* (char[] title, int width, int height, int scale): 1 if the window opened */
void chip_sys_window_open(slot_t *args, slot_t *top) {
	object_t *title = args[0].is_ref ? args[0].ref : NULL;

	if(display) {
		chip_rt_fail(NULL, -1, "window_open: a window is open already");
	}
	if(!title || title->kind != RT_KIND_BYTES) {
		chip_rt_fail(NULL, -1, "window_open: the title must be a char[]");
	}
	width  = (int)args[1].i;
	height = (int)args[2].i;
	scale  = (int)args[3].i;
	if(width <= 0 || height <= 0 || scale <= 0 || (int64_t)width * height * scale * scale > (1 << 26)) {
		chip_rt_fail(NULL, -1, "window_open: invalid size %lld x %lld, scale %lld", (long long)args[1].i, (long long)args[2].i, (long long)args[3].i);
	}

	result(args, 0);
	if(!load_x11()) {
		return;
	}
	display = x_XOpenDisplay(NULL);
	if(!display) {
		dprintf(2, "chip: cannot open a window: no X display (is DISPLAY set?)\n");
		return;
	}

	int         screen = x_XDefaultScreen(display);
	x_visual_t *visual = x_XDefaultVisual(display, screen);
	int         depth  = x_XDefaultDepth(display, screen);
	int         w = width * scale, h = height * scale;

	channel(visual->red_mask, 0);
	channel(visual->green_mask, 1);
	channel(visual->blue_mask, 2);

	char *pixels = calloc((size_t)w * h, 4);
	image = pixels ? x_XCreateImage(display, visual, (unsigned)depth, X_Z_PIXMAP, 0, pixels, (unsigned)w, (unsigned)h, 32, 0) : NULL;
	if(!image || (image->bits_per_pixel != 32 && image->bits_per_pixel != 16)) {
		dprintf(2, "chip: cannot open a window: the display has an unsupported pixel format\n");
		x_XCloseDisplay(display);
		display = NULL;
		return;
	}
	image->byte_order = X_LSB_FIRST;

	window = x_XCreateSimpleWindow(display, x_XRootWindow(display, screen), 0, 0, (unsigned)w, (unsigned)h, 0,
	                               x_XBlackPixel(display, screen), x_XBlackPixel(display, screen));
	gc = x_XDefaultGC(display, screen);

	/* a fixed size, the window manager's close button sends WM_DELETE_WINDOW */
	x_size_hints_t hints;
	memset(&hints, 0, sizeof(hints));
	hints.flags      = X_MIN_SIZE | X_MAX_SIZE;
	hints.min_width  = hints.max_width  = w;
	hints.min_height = hints.max_height = h;
	x_XSetWMNormalHints(display, window, &hints);
	delete_atom = x_XInternAtom(display, "WM_DELETE_WINDOW", 0);
	x_XSetWMProtocols(display, window, &delete_atom, 1);

	char *name = strndup((const char *)title->slots, (size_t)title->count);
	x_XStoreName(display, window, name ? name : "chip");
	free(name);

	x_XSelectInput(display, window, X_KEY_PRESS_MASK | X_KEY_RELEASE_MASK | X_BUTTON_MASKS | X_ENTER_MASK | X_MOTION_MASK |
	                                X_EXPOSURE_MASK | X_FOCUS_MASK);
	/* held keys repeat as presses only, without releases in between */
	int supported;
	x_XkbSetDetectableAutoRepeat(display, 1, &supported);
	x_XMapWindow(display, window);
	x_XSync(display, 0);

	pointer_known = 0;
	pointer_x     = w / 2;
	pointer_y     = h / 2;
	motion_x      = motion_y = 0;
	grab_wanted   = grabbed = warping = 0;
	result(args, 1);
}

static void put_image(void) {
	x_XPutImage(display, window, gc, image, 0, 0, 0, 0, (unsigned)(width * scale), (unsigned)(height * scale));
}

static uint32_t channel_value(int64_t rgb, int index) {
	uint32_t value = (uint32_t)(rgb >> (16 - 8 * index)) & 0xff;
	return bits[index] >= 8 ? value << (bits[index] - 8) << shifts[index] : value >> (8 - bits[index]) << shifts[index];
}

/* (int[] pixels): width * height 0xRRGGBB values, row by row; 0 if no window is open */
void chip_sys_window_draw(slot_t *args, slot_t *top) {
	object_t *pixels = args[0].is_ref ? args[0].ref : NULL;

	if(!pixels || pixels->kind != RT_KIND_SLOTS || pixels->count != (int64_t)width * height) {
		chip_rt_fail(NULL, -1, "window_draw: the pixels must be an int[] of width * height values");
	}
	if(!display) {
		result(args, 0);
		return;
	}

	int line = image->bytes_per_line;
	for(int y = 0; y < height; y++) {
		for(int x = 0; x < width; x++) {
			int64_t  rgb   = pixels->slots[y * width + x].i;
			uint32_t value = channel_value(rgb, 0) | channel_value(rgb, 1) | channel_value(rgb, 2);
			for(int sy = 0; sy < scale; sy++) {
				char *row = image->data + (size_t)(y * scale + sy) * line;
				for(int sx = 0; sx < scale; sx++) {
					int px = x * scale + sx;
					if(image->bits_per_pixel == 32) {
						memcpy(row + px * 4, &value, 4);
					} else {
						uint16_t short_value = (uint16_t)value;
						memcpy(row + px * 2, &short_value, 2);
					}
				}
			}
		}
	}

	put_image();
	/* waits until the server has drawn it, so frames do not pile up */
	x_XSync(display, 0);
	result(args, 1);
}

static int key_code(unsigned long keysym) {
	if(keysym >= 'a' && keysym <= 'z') {
		return (int)keysym;
	}
	if(keysym >= 'A' && keysym <= 'Z') {
		return (int)keysym - 'A' + 'a';
	}
	if(keysym >= 0x20 && keysym <= 0x7e) {
		return (int)keysym;
	}
	if(keysym >= 0xffbe && keysym <= 0xffc9) {
		return KEY_F1 + (int)(keysym - 0xffbe);       /* F1 - F12 */
	}
	if(keysym >= 0xffb0 && keysym <= 0xffb9) {
		return KEY_KEYPAD_0 + (int)(keysym - 0xffb0); /* KP_0 - KP_9 */
	}
	switch(keysym) {
		case 0xff08: return KEY_BACKSPACE;
		case 0xff09: return KEY_TAB;
		case 0xff0d: case 0xff8d: return KEY_ENTER;  /* Return, KP_Enter */
		case 0xff1b: return KEY_ESCAPE;
		case 0xff52: return KEY_UP;
		case 0xff54: return KEY_DOWN;
		case 0xff51: return KEY_LEFT;
		case 0xff53: return KEY_RIGHT;
		case 0xffe1: case 0xffe2: return KEY_SHIFT;
		case 0xffe3: case 0xffe4: return KEY_CONTROL;
		case 0xffe9: case 0xffea: case 0xfe03: return KEY_ALT;   /* Alt_L, Alt_R, AltGr */
		case 0xff63: return KEY_INSERT;
		case 0xffff: return KEY_DELETE;
		case 0xff50: return KEY_HOME;
		case 0xff57: return KEY_END;
		case 0xff55: return KEY_PAGE_UP;
		case 0xff56: return KEY_PAGE_DOWN;
		/* the keypad without num lock */
		case 0xff9e: return KEY_KEYPAD_0;     /* KP_Insert */
		case 0xff9c: return KEY_KEYPAD_0 + 1; /* KP_End */
		case 0xff99: return KEY_KEYPAD_0 + 2; /* KP_Down */
		case 0xff9b: return KEY_KEYPAD_0 + 3; /* KP_Page_Down */
		case 0xff96: return KEY_KEYPAD_0 + 4; /* KP_Left */
		case 0xff9d: return KEY_KEYPAD_0 + 5; /* KP_Begin */
		case 0xff98: return KEY_KEYPAD_0 + 6; /* KP_Right */
		case 0xff95: return KEY_KEYPAD_0 + 7; /* KP_Home */
		case 0xff97: return KEY_KEYPAD_0 + 8; /* KP_Up */
		case 0xff9a: return KEY_KEYPAD_0 + 9; /* KP_Page_Up */
	}
	return 0;
}

static int grab_pointer(void) {
	if(!invisible_cursor) {
		static const char blank[1];
		x_color_t black;
		memset(&black, 0, sizeof(black));
		x_id_t pixmap = x_XCreateBitmapFromData(display, window, blank, 1, 1);
		invisible_cursor = x_XCreatePixmapCursor(display, pixmap, pixmap, &black, &black, 0, 0);
		x_XFreePixmap(display, pixmap);
	}
	grabbed = x_XGrabPointer(display, window, 1, X_BUTTON_MASKS | X_MOTION_MASK, X_GRAB_MODE_ASYNC, X_GRAB_MODE_ASYNC,
	                         window, invisible_cursor, 0) == X_GRAB_SUCCESS;
	warping = 0;
	return grabbed;
}

static void ungrab_pointer(void) {
	if(grabbed) {
		x_XUngrabPointer(display, 0);
		grabbed = 0;
	}
}

/* a grabbed pointer goes back to the middle of the window once the events are read */
static void center_pointer(void) {
	int center_x = width * scale / 2, center_y = height * scale / 2;
	if(warping > 0) {
		warping--;
	}
	if(grabbed && !warping && (pointer_x != center_x || pointer_y != center_y)) {
		x_XWarpPointer(display, 0, window, 0, 0, 0, 0, center_x, center_y);
		warping = 30;
	}
}

static void pointer_moved(int x, int y) {
	if(warping && x == width * scale / 2 && y == height * scale / 2) {
		/* the event of the warp, not a motion */
		warping = 0;
	} else if(pointer_known) {
		motion_x += x - pointer_x;
		motion_y += y - pointer_y;
	}
	pointer_known = 1;
	pointer_x     = x;
	pointer_y     = y;
}

static int button_code(unsigned int button) {
	switch(button) {
		case 1: return MOUSE_LEFT;
		case 2: return MOUSE_MIDDLE;
		case 3: return MOUSE_RIGHT;
		case 4: return WHEEL_UP;
		case 5: return WHEEL_DOWN;
	}
	return 0;
}

/*
	(): the next event, 0 if there is none: a key or mouse button code for a
	press, minus the code for a release, or EVENT_CLOSE, EVENT_FOCUS_IN and
	EVENT_FOCUS_OUT. The wheel gives presses only. Pointer motion is no
	event: it adds up for window_mouse.
*/
void chip_sys_window_event(slot_t *args, slot_t *top) {
	result(args, 0);
	while(display && x_XPending(display) > 0) {
		x_event_t event;
		x_XNextEvent(display, &event);
		switch(event.type) {
			case X_BUTTON_PRESS:
			case X_BUTTON_RELEASE: {
				int code = button_code(event.button.button);
				pointer_moved(event.button.x, event.button.y);
				if(code && (event.type == X_BUTTON_PRESS || (code != WHEEL_UP && code != WHEEL_DOWN))) {
					result(args, event.type == X_BUTTON_PRESS ? code : -code);
					return;
				}
			}
			break;
			case X_MOTION_NOTIFY:
				pointer_moved(event.motion.x, event.motion.y);
			break;
			case X_ENTER_NOTIFY:
				/* back in the window, maybe somewhere else: no motion; XCrossingEvent starts like XMotionEvent */
				pointer_known = 0;
				pointer_moved(event.motion.x, event.motion.y);
			break;
			case X_KEY_PRESS:
			case X_KEY_RELEASE: {
				int code = key_code(x_XLookupKeysym(&event.key, 0));
				if(code) {
					result(args, event.type == X_KEY_PRESS ? code : -code);
					return;
				}
			}
			break;
			case X_FOCUS_IN:
			case X_FOCUS_OUT: {
				/* like SDL: not the focus moving for a keyboard grab, to a child window or with the pointer */
				int mode = event.focus.mode, detail = event.focus.detail;
				if(mode != X_NOTIFY_GRAB && mode != X_NOTIFY_UNGRAB && detail != X_NOTIFY_INFERIOR && detail != X_NOTIFY_POINTER) {
					/* give the pointer back while another window has the focus */
					if(event.type == X_FOCUS_OUT) {
						ungrab_pointer();
					} else if(grab_wanted) {
						grab_pointer();
					}
					result(args, event.type == X_FOCUS_IN ? EVENT_FOCUS_IN : EVENT_FOCUS_OUT);
					return;
				}
			}
			break;
			case X_EXPOSE:
				put_image();
			break;
			case X_CLIENT_MESSAGE:
				if((x_id_t)event.client.data[0] == delete_atom) {
					result(args, EVENT_CLOSE);
					return;
				}
			break;
		}
	}
	if(display) {
		center_pointer();
	}
}

/*
	(int[] state): state[0] and state[1] become the pointer's position in
	framebuffer pixels, state[2] and state[3] how far it moved in window
	pixels since the last call, with the events read so far; 0 if no window
	is open
*/
void chip_sys_window_mouse(slot_t *args, slot_t *top) {
	object_t *state = args[0].is_ref ? args[0].ref : NULL;
	if(!state || state->kind != RT_KIND_SLOTS || state->count < 4) {
		chip_rt_fail(NULL, -1, "window_mouse: the state must be an int[] of at least 4 values");
	}
	int64_t values[4] = { pointer_x / (scale ? scale : 1), pointer_y / (scale ? scale : 1), motion_x, motion_y };
	for(int i = 0; i < 4; i++) {
		state->slots[i].i      = values[i];
		state->slots[i].is_ref = 0;
	}
	motion_x = motion_y = 0;
	result(args, display != NULL);
}

/*
	(int on): 1 hides the pointer and keeps it in the window, so the motion
	never stops at an edge, until 0 gives it back. Returns 1 if the pointer
	is grabbed; while another window has the focus it is not, and the grab
	comes back with the focus.
*/
void chip_sys_window_grab(slot_t *args, slot_t *top) {
	grab_wanted = args[0].i != 0;
	if(!display) {
		result(args, 0);
		return;
	}
	if(grab_wanted && !grabbed) {
		grab_pointer();
	} else if(!grab_wanted) {
		ungrab_pointer();
	}
	result(args, grabbed);
}

/* (): closes the window */
void chip_sys_window_close(slot_t *args, slot_t *top) {
	if(display) {
		ungrab_pointer();
		invisible_cursor = 0;
		x_XDestroyWindow(display, window);
		x_XCloseDisplay(display);
		display = NULL;
	}
	result(args, 0);
}
