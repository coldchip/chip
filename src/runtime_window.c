/*
	Window syscalls: one window showing a framebuffer of 0xRRGGBB ints,
	scaled up, and the keyboard and mouse events it receives. The window
	can be resized and made full screen: the framebuffer is scaled to the
	largest size that fits, its shape kept, with black bars around it.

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

typedef struct x_configure_event_t {
	int            type;
	unsigned long  serial;
	int            send_event;
	x_display_t   *display;
	x_id_t         event, window;
	int            x, y;
	int            width, height;
	int            border_width;
	x_id_t         above;
	int            override_redirect;
} x_configure_event_t;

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
	x_configure_event_t       configure;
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
	X_CONFIGURE_NOTIFY = 22,
	X_CLIENT_MESSAGE   = 33,

	X_KEY_PRESS_MASK   = 1 << 0,
	X_KEY_RELEASE_MASK = 1 << 1,
	X_BUTTON_MASKS     = 1 << 2 | 1 << 3,   /* ButtonPressMask, ButtonReleaseMask */
	X_ENTER_MASK       = 1 << 4,
	X_MOTION_MASK      = 1 << 6,
	X_EXPOSURE_MASK    = 1 << 15,
	X_STRUCTURE_MASK   = 1 << 17,
	X_SUBSTRUCTURE_NOTIFY_MASK   = 1 << 19,
	X_SUBSTRUCTURE_REDIRECT_MASK = 1 << 20,
	X_FOCUS_MASK       = 1 << 21,

	X_ATOM_ATOM        = 4,     /* XA_ATOM */
	X_ATOM_WINDOW      = 33,    /* XA_WINDOW */
	X_PROP_REPLACE     = 0,

	X_NOTIFY_GRAB      = 1,
	X_NOTIFY_UNGRAB    = 2,
	X_NOTIFY_INFERIOR  = 2,
	X_NOTIFY_POINTER   = 5,

	X_GRAB_MODE_ASYNC  = 1,
	X_GRAB_SUCCESS     = 0,

	X_Z_PIXMAP         = 2,
	X_LSB_FIRST        = 0,
	X_MIN_SIZE         = 1 << 4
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
	X_FUNCTION(int, XDestroyImage, (x_image_t *)) \
	X_FUNCTION(int, XMoveResizeWindow, (x_display_t *, x_id_t, int, int, unsigned, unsigned)) \
	X_FUNCTION(int, XDisplayWidth, (x_display_t *, int)) \
	X_FUNCTION(int, XDisplayHeight, (x_display_t *, int)) \
	X_FUNCTION(int, XSendEvent, (x_display_t *, x_id_t, int, long, x_event_t *)) \
	X_FUNCTION(int, XChangeProperty, (x_display_t *, x_id_t, x_id_t, x_id_t, int, int, const unsigned char *, int)) \
	X_FUNCTION(int, XGetWindowProperty, (x_display_t *, x_id_t, x_id_t, long, long, int, x_id_t, x_id_t *, int *, unsigned long *, unsigned long *, unsigned char **)) \
	X_FUNCTION(int, XFree, (void *)) \
	X_FUNCTION(int, XCloseDisplay, (x_display_t *))

#define X_FUNCTION(type, name, params) static type (*x_##name) params;
X_FUNCTIONS
#undef X_FUNCTION

static x_display_t *display;
static int          screen;
static x_id_t       root, window;
static x_visual_t  *visual;
static int          depth;
static x_gc_t      *gc;
static x_id_t       delete_atom;
static int          shifts[3], bits[3];     /* red, green and blue in a pixel of the window's visual */

/*
	The framebuffer is width x height. The window is window_w x window_h,
	and image as large; the framebuffer shows in it at view_x, view_y,
	view_w x view_h, column x of the view being columns[x] of the
	framebuffer. row holds a row of the framebuffer in the window's pixels.
*/
static int          width, height, scale;
static int          window_x, window_y, window_w, window_h;
static x_image_t   *image;
static int          view_x, view_y, view_w, view_h;
static int         *columns;
static uint32_t    *row;

/* full screen, and where the window was before, for doing it without a window manager */
static int          fullscreen, saved_x, saved_y, saved_w, saved_h;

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

static int make_image(void);

/* (char[] title, int width, int height, int scale): 1 if the window opened, width * height * scale * scale pixels large */
void chip_sys_window_open(slot_t *args) {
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

	screen = x_XDefaultScreen(display);
	root   = x_XRootWindow(display, screen);
	visual = x_XDefaultVisual(display, screen);
	depth  = x_XDefaultDepth(display, screen);
	window_x = window_y = 0;
	window_w = width * scale;
	window_h = height * scale;

	channel(visual->red_mask, 0);
	channel(visual->green_mask, 1);
	channel(visual->blue_mask, 2);

	row = malloc((size_t)width * sizeof(uint32_t));
	if(!row || !make_image()) {
		dprintf(2, "chip: cannot open a window: the display has an unsupported pixel format\n");
		free(row);
		row = NULL;
		x_XCloseDisplay(display);
		display = NULL;
		return;
	}

	window = x_XCreateSimpleWindow(display, root, 0, 0, (unsigned)window_w, (unsigned)window_h, 0,
	                               x_XBlackPixel(display, screen), x_XBlackPixel(display, screen));
	gc = x_XDefaultGC(display, screen);

	/* any size from the framebuffer's up; the window manager's close button sends WM_DELETE_WINDOW */
	x_size_hints_t hints;
	memset(&hints, 0, sizeof(hints));
	hints.flags      = X_MIN_SIZE;
	hints.min_width  = width;
	hints.min_height = height;
	x_XSetWMNormalHints(display, window, &hints);
	delete_atom = x_XInternAtom(display, "WM_DELETE_WINDOW", 0);
	x_XSetWMProtocols(display, window, &delete_atom, 1);

	char *name = strndup((const char *)title->slots, (size_t)title->count);
	x_XStoreName(display, window, name ? name : "chip");
	free(name);

	x_XSelectInput(display, window, X_KEY_PRESS_MASK | X_KEY_RELEASE_MASK | X_BUTTON_MASKS | X_ENTER_MASK | X_MOTION_MASK |
	                                X_EXPOSURE_MASK | X_STRUCTURE_MASK | X_FOCUS_MASK);
	/* held keys repeat as presses only, without releases in between */
	int supported;
	x_XkbSetDetectableAutoRepeat(display, 1, &supported);
	x_XMapWindow(display, window);
	x_XSync(display, 0);

	pointer_known = 0;
	pointer_x     = window_w / 2;
	pointer_y     = window_h / 2;
	motion_x      = motion_y = 0;
	grab_wanted   = grabbed = warping = 0;
	fullscreen    = 0;
	result(args, 1);
}

/*
	A black image as large as the window, and where the framebuffer goes in
	it: as large as fits with its shape kept, in the middle. 0 if the
	display's pixels are not 16 or 32 bits.
*/
static int make_image(void) {
	char      *pixels = calloc((size_t)window_w * window_h, 4);
	x_image_t *made   = pixels ? x_XCreateImage(display, visual, (unsigned)depth, X_Z_PIXMAP, 0, pixels,
	                                            (unsigned)window_w, (unsigned)window_h, 32, 0) : NULL;
	int       *view   = NULL;
	if(made && (made->bits_per_pixel == 32 || made->bits_per_pixel == 16)) {
		if((int64_t)window_w * height <= (int64_t)window_h * width) {
			view_w = window_w;
			view_h = (int)((int64_t)window_w * height / width);
		} else {
			view_w = (int)((int64_t)window_h * width / height);
			view_h = window_h;
		}
		view_w = view_w < 1 ? 1 : view_w;
		view_h = view_h < 1 ? 1 : view_h;
		view = malloc((size_t)view_w * sizeof(int));
	}
	if(!view) {
		if(made) {
			x_XDestroyImage(made);   /* frees pixels too */
		} else {
			free(pixels);
		}
		return 0;
	}
	made->byte_order = X_LSB_FIRST;
	if(image) {
		x_XDestroyImage(image);
	}
	image = made;
	free(columns);
	columns = view;
	view_x = (window_w - view_w) / 2;
	view_y = (window_h - view_h) / 2;
	for(int x = 0; x < view_w; x++) {
		columns[x] = (int)((int64_t)x * width / view_w);
	}
	return 1;
}

/* the whole image, after the window was covered or resized, or only the framebuffer in it */
static void put_image(int whole) {
	if(whole) {
		x_XPutImage(display, window, gc, image, 0, 0, 0, 0, (unsigned)image->width, (unsigned)image->height);
	} else {
		x_XPutImage(display, window, gc, image, view_x, view_y, view_x, view_y, (unsigned)view_w, (unsigned)view_h);
	}
}

static uint32_t channel_value(int64_t rgb, int index) {
	uint32_t value = (uint32_t)(rgb >> (16 - 8 * index)) & 0xff;
	return bits[index] >= 8 ? value << (bits[index] - 8) << shifts[index] : value >> (8 - bits[index]) << shifts[index];
}

/* (int[] pixels): width * height 0xRRGGBB values, row by row; 0 if no window is open */
void chip_sys_window_draw(slot_t *args) {
	object_t *pixels = args[0].is_ref ? args[0].ref : NULL;

	if(!pixels || pixels->kind != RT_KIND_SLOTS || pixels->count != (int64_t)width * height) {
		chip_rt_fail(NULL, -1, "window_draw: the pixels must be an int[] of width * height values");
	}
	if(!display) {
		result(args, 0);
		return;
	}

	/* a new image when the window changed size, the old one's bars are gone with it */
	int whole = 0;
	if(image->width != window_w || image->height != window_h) {
		if(!make_image()) {
			chip_rt_fail(NULL, -1, "window_draw: out of memory for a %d x %d window", window_w, window_h);
		}
		whole = 1;
	}

	/* each row of the framebuffer turned into the window's pixels once, then spread over the rows of the view it covers */
	int   line = image->bytes_per_line;
	int   wide = image->bits_per_pixel == 32;
	int   last = -1;
	char *previous = NULL;
	for(int y = 0; y < view_h; y++) {
		int   source = (int)((int64_t)y * height / view_h);
		char *out    = image->data + (size_t)(view_y + y) * line + (size_t)view_x * (wide ? 4 : 2);
		if(source == last) {
			memcpy(out, previous, (size_t)view_w * (wide ? 4 : 2));
		} else {
			const slot_t *in = &pixels->slots[(int64_t)source * width];
			for(int x = 0; x < width; x++) {
				int64_t rgb = in[x].i;
				row[x] = channel_value(rgb, 0) | channel_value(rgb, 1) | channel_value(rgb, 2);
			}
			if(wide) {
				uint32_t *pixel = (uint32_t *)out;
				for(int x = 0; x < view_w; x++) {
					pixel[x] = row[columns[x]];
				}
			} else {
				uint16_t *pixel = (uint16_t *)out;
				for(int x = 0; x < view_w; x++) {
					pixel[x] = (uint16_t)row[columns[x]];
				}
			}
			last = source;
		}
		previous = out;
	}

	put_image(whole);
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
	int center_x = window_w / 2, center_y = window_h / 2;
	if(warping > 0) {
		warping--;
	}
	if(grabbed && !warping && (pointer_x != center_x || pointer_y != center_y)) {
		x_XWarpPointer(display, 0, window, 0, 0, 0, 0, center_x, center_y);
		warping = 30;
	}
}

static void pointer_moved(int x, int y) {
	if(warping && x == window_w / 2 && y == window_h / 2) {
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
void chip_sys_window_event(slot_t *args) {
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
				/* a resized window gets its new image with the next frame */
				if(image->width == window_w && image->height == window_h) {
					put_image(1);
				}
			break;
			case X_CONFIGURE_NOTIFY:
				if(event.configure.window == window) {
					window_x = event.configure.x;
					window_y = event.configure.y;
					window_w = event.configure.width > 0 ? event.configure.width : 1;
					window_h = event.configure.height > 0 ? event.configure.height : 1;
				}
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

/* a position in the window to one in the framebuffer, rounding down; outside it on the bars around it */
static int64_t to_framebuffer(int position, int start, int size, int frame) {
	int64_t scaled = (int64_t)(position - start) * frame;
	return scaled >= 0 ? scaled / size : -((-scaled + size - 1) / size);
}

/*
	(int[] state): state[0] and state[1] become the pointer's position in
	framebuffer pixels, state[2] and state[3] how far it moved in window
	pixels since the last call, with the events read so far; 0 if no window
	is open
*/
void chip_sys_window_mouse(slot_t *args) {
	object_t *state = args[0].is_ref ? args[0].ref : NULL;
	if(!state || state->kind != RT_KIND_SLOTS || state->count < 4) {
		chip_rt_fail(NULL, -1, "window_mouse: the state must be an int[] of at least 4 values");
	}
	int64_t values[4] = { 0, 0, motion_x, motion_y };
	if(display) {
		values[0] = to_framebuffer(pointer_x, view_x, view_w, width);
		values[1] = to_framebuffer(pointer_y, view_y, view_h, height);
	}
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
void chip_sys_window_grab(slot_t *args) {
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

/* whether a window manager that knows the EWMH, and so _NET_WM_STATE_FULLSCREEN, runs */
static int ewmh_window_manager(void) {
	x_id_t check = x_XInternAtom(display, "_NET_SUPPORTING_WM_CHECK", 1);
	if(!check) {
		return 0;
	}
	x_id_t         type;
	int            format;
	unsigned long  count, after;
	unsigned char *data = NULL;
	int found = x_XGetWindowProperty(display, root, check, 0, 1, 0, X_ATOM_WINDOW, &type, &format, &count, &after, &data) == 0 &&
	            data && count == 1;
	if(data) {
		x_XFree(data);
	}
	return found;
}

/*
	(int on): 1 shows the window on the whole screen, 0 as it was; returns
	1 if it asked for it. A window manager does it when it gets the EWMH
	request; without one the window covers the screen itself.
*/
void chip_sys_window_fullscreen(slot_t *args) {
	int on = args[0].i != 0;
	result(args, 0);
	if(!display) {
		return;
	}
	if(ewmh_window_manager()) {
		x_id_t state = x_XInternAtom(display, "_NET_WM_STATE", 0);
		x_id_t full  = x_XInternAtom(display, "_NET_WM_STATE_FULLSCREEN", 0);
		/* the property for a window manager that has not taken the window yet, the message for one that has */
		x_XChangeProperty(display, window, state, X_ATOM_ATOM, 32, X_PROP_REPLACE, (const unsigned char *)&full, on ? 1 : 0);
		x_event_t event;
		memset(&event, 0, sizeof(event));
		event.client.type         = X_CLIENT_MESSAGE;
		event.client.display      = display;
		event.client.window       = window;
		event.client.message_type = state;
		event.client.format       = 32;
		event.client.data[0]      = on;    /* _NET_WM_STATE_ADD or _NET_WM_STATE_REMOVE */
		event.client.data[1]      = (long)full;
		event.client.data[3]      = 1;     /* from a normal application */
		x_XSendEvent(display, root, 0, X_SUBSTRUCTURE_REDIRECT_MASK | X_SUBSTRUCTURE_NOTIFY_MASK, &event);
	} else if(on && !fullscreen) {
		saved_x = window_x;
		saved_y = window_y;
		saved_w = window_w;
		saved_h = window_h;
		x_XMoveResizeWindow(display, window, 0, 0, (unsigned)x_XDisplayWidth(display, screen), (unsigned)x_XDisplayHeight(display, screen));
	} else if(!on && fullscreen) {
		x_XMoveResizeWindow(display, window, saved_x, saved_y, (unsigned)saved_w, (unsigned)saved_h);
	}
	fullscreen = on;
	x_XSync(display, 0);
	result(args, 1);
}

/* (): closes the window */
void chip_sys_window_close(slot_t *args) {
	if(display) {
		ungrab_pointer();
		invisible_cursor = 0;
		x_XDestroyImage(image);
		image = NULL;
		x_XDestroyWindow(display, window);
		x_XCloseDisplay(display);
		display = NULL;
		free(columns);
		free(row);
		columns = NULL;
		row = NULL;
	}
	result(args, 0);
}
