/*
	Window syscalls: one window showing a framebuffer of 0xRRGGBB ints,
	scaled up, and the keyboard events it receives.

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
	X_FOCUS_IN         = 9,
	X_FOCUS_OUT        = 10,
	X_EXPOSE           = 12,
	X_CLIENT_MESSAGE   = 33,

	X_KEY_PRESS_MASK   = 1 << 0,
	X_KEY_RELEASE_MASK = 1 << 1,
	X_EXPOSURE_MASK    = 1 << 15,
	X_FOCUS_MASK       = 1 << 21,

	X_NOTIFY_GRAB      = 1,
	X_NOTIFY_UNGRAB    = 2,
	X_NOTIFY_INFERIOR  = 2,
	X_NOTIFY_POINTER   = 5,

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

/* key codes of SYS_WINDOW_EVENT, matching libchip/Window.chip */
enum {
	KEY_BACKSPACE = 8, KEY_TAB = 9, KEY_ENTER = 10, KEY_ESCAPE = 27, KEY_SPACE = 32,
	KEY_UP = 256, KEY_DOWN, KEY_LEFT, KEY_RIGHT,
	KEY_SHIFT, KEY_CONTROL, KEY_ALT,
	KEY_INSERT, KEY_DELETE, KEY_HOME, KEY_END, KEY_PAGE_UP, KEY_PAGE_DOWN,
	KEY_F1 = 270,
	KEY_KEYPAD_0 = 290,
	EVENT_CLOSE = 512, EVENT_FOCUS_IN, EVENT_FOCUS_OUT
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

	x_XSelectInput(display, window, X_KEY_PRESS_MASK | X_KEY_RELEASE_MASK | X_EXPOSURE_MASK | X_FOCUS_MASK);
	/* held keys repeat as presses only, without releases in between */
	int supported;
	x_XkbSetDetectableAutoRepeat(display, 1, &supported);
	x_XMapWindow(display, window);
	x_XSync(display, 0);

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

/*
	(): the next event, 0 if there is none: a key code for a key press,
	minus the code for a release, or EVENT_CLOSE, EVENT_FOCUS_IN and
	EVENT_FOCUS_OUT
*/
void chip_sys_window_event(slot_t *args, slot_t *top) {
	result(args, 0);
	while(display && x_XPending(display) > 0) {
		x_event_t event;
		x_XNextEvent(display, &event);
		switch(event.type) {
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
}

/* (): closes the window */
void chip_sys_window_close(slot_t *args, slot_t *top) {
	if(display) {
		x_XDestroyWindow(display, window);
		x_XCloseDisplay(display);
		display = NULL;
	}
	result(args, 0);
}
