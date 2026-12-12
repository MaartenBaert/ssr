/*
This file is part of a modified version of SimpleScreenRecorder (added December 2026).

It is free software: you can redistribute it and/or modify it under the terms of the
GNU General Public License as published by the Free Software Foundation, either
version 3 of the License, or (at your option) any later version.
It is distributed WITHOUT ANY WARRANTY. See the GNU General Public License.
*/

#include "X11DesktopCompose.h"

#include <X11/Xatom.h>
#include <X11/extensions/Xcomposite.h>
#include <X11/extensions/Xrender.h>
#include <X11/extensions/shape.h>

#include <algorithm>
#include <chrono>
#include <fstream>

// After coming back to the home desktop, keep rebuilding the picture this long, so the
// desktop switching animation doesn't end up in the video.
static const long long RETURN_HOLD_MS = 700;

// Room around the recorder's window for the shadow the window manager draws.
static const int SHADOW_MARGIN = 48;

static const unsigned long ALL_DESKTOPS = 0xffffffffUL;

// Windows can disappear between being listed and being read; those errors are expected.
static Display *g_quiet_display = NULL;
static XErrorHandler g_previous_handler = NULL;
static int QuietErrorHandler(Display *display, XErrorEvent *event) {
	if(display == g_quiet_display)
		return 0;
	return g_previous_handler(display, event);
}

namespace {
struct QuietErrors {
	Display *m_display;
	QuietErrors(Display *display) : m_display(display) {
		g_quiet_display = display;
		g_previous_handler = XSetErrorHandler(QuietErrorHandler);
	}
	~QuietErrors() {
		XSync(m_display, False);
		XSetErrorHandler(g_previous_handler);
	}
};
}

static long long NowMs() {
	return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Reads a property made of 32-bit values (which Xlib hands over as longs).
static std::vector<unsigned long> GetLongs(Display *display, Window window, const char *name) {
	std::vector<unsigned long> result;
	Atom type;
	int format;
	unsigned long count, left;
	unsigned char *data = NULL;
	if(XGetWindowProperty(display, window, XInternAtom(display, name, False), 0, 4096, False, AnyPropertyType,
						  &type, &format, &count, &left, &data) == Success && data != NULL) {
		if(format == 32) {
			unsigned long *values = (unsigned long*) data;
			result.assign(values, values + count);
		}
		XFree(data);
	}
	return result;
}

// The window manager puts a frame around most windows; find the root's own child.
static Window TopLevel(Display *display, Window window) {
	while(true) {
		Window root, parent = None, *children = NULL;
		unsigned int count;
		if(!XQueryTree(display, window, &root, &parent, &children, &count))
			return None;
		if(children != NULL)
			XFree(children);
		if(parent == root || parent == None)
			return window;
		window = parent;
	}
}

static std::string ProgramName(unsigned long pid) {
	std::string name;
	std::ifstream file("/proc/" + std::to_string(pid) + "/comm");
	std::getline(file, name);
	return name;
}

X11DesktopCompose::X11DesktopCompose(Display *display, unsigned long own_pid) {
	m_display = display;
	m_root = DefaultRootWindow(display);
	m_depth = DefaultDepth(display, DefaultScreen(display));
	m_visual = DefaultVisual(display, DefaultScreen(display));
	m_own_pid = own_pid;
	m_own_name = ProgramName(own_pid);
	m_pixmap = None;
	m_pixmap_width = m_pixmap_height = 0;
	m_hold_until = 0;
}

X11DesktopCompose::~X11DesktopCompose() {
	if(m_pixmap != None)
		XFreePixmap(m_display, m_pixmap);
}

int X11DesktopCompose::CurrentDesktop(Display *display) {
	std::vector<unsigned long> value = GetLongs(display, DefaultRootWindow(display), "_NET_CURRENT_DESKTOP");
	return (value.empty())? -1 : (int) value[0];
}

bool X11DesktopCompose::IsRecorder(unsigned long pid) {
	return pid == m_own_pid || (pid != 0 && !m_own_name.empty() && ProgramName(pid) == m_own_name);
}

std::vector<X11DesktopCompose::WindowInfo> X11DesktopCompose::ListWindows() {
	std::vector<WindowInfo> result;
	Atom hidden = XInternAtom(m_display, "_NET_WM_STATE_HIDDEN", False);
	// bottom to top
	for(unsigned long client : GetLongs(m_display, m_root, "_NET_CLIENT_LIST_STACKING")) {
		WindowInfo info;
		info.client = client;
		info.frame = TopLevel(m_display, client);
		if(info.frame == None)
			continue;
		std::vector<unsigned long> pid = GetLongs(m_display, client, "_NET_WM_PID");
		std::vector<unsigned long> desktop = GetLongs(m_display, client, "_NET_WM_DESKTOP");
		std::vector<unsigned long> state = GetLongs(m_display, client, "_NET_WM_STATE");
		info.pid = (pid.empty())? 0 : pid[0];
		info.desktop = (desktop.empty())? ALL_DESKTOPS : desktop[0];
		info.hidden = std::find(state.begin(), state.end(), hidden) != state.end();
		result.push_back(info);
	}
	return result;
}

std::vector<XRectangle> X11DesktopCompose::OwnRectangles(const std::vector<WindowInfo> &windows, int current, int x, int y, unsigned int width, unsigned int height) {
	std::vector<XRectangle> result;

	// the usable part of the screen (without panels), so the shadow margin doesn't eat the panel
	std::vector<unsigned long> area = GetLongs(m_display, m_root, "_NET_WORKAREA");

	auto add = [&](Window window, int margin) {
		XWindowAttributes attributes;
		if(!XGetWindowAttributes(m_display, window, &attributes) || attributes.map_state != IsViewable || attributes.c_class != InputOutput)
			return;
		// a shaped window (such as the recording area outline) only covers its shape
		int count = 0, order;
		XRectangle *shape = XShapeGetRectangles(m_display, window, ShapeBounding, &count, &order);
		for(int i = 0; i < count; ++i) {
			int x1 = attributes.x + attributes.border_width + shape[i].x, y1 = attributes.y + attributes.border_width + shape[i].y;
			int x2 = x1 + shape[i].width, y2 = y1 + shape[i].height;
			int mx1 = x1 - margin, my1 = y1 - margin, mx2 = x2 + margin, my2 = y2 + margin;
			if(area.size() >= 4) {
				mx1 = std::min(x1, std::max(mx1, (int) area[0]));
				my1 = std::min(y1, std::max(my1, (int) area[1]));
				mx2 = std::max(x2, std::min(mx2, (int) (area[0] + area[2])));
				my2 = std::max(y2, std::min(my2, (int) (area[1] + area[3])));
			}
			mx1 = std::max(mx1 - x, 0);
			my1 = std::max(my1 - y, 0);
			mx2 = std::min(mx2 - x, (int) width);
			my2 = std::min(my2 - y, (int) height);
			if(mx2 > mx1 && my2 > my1) {
				XRectangle rect = {(short) mx1, (short) my1, (unsigned short) (mx2 - mx1), (unsigned short) (my2 - my1)};
				result.push_back(rect);
			}
		}
		if(shape != NULL)
			XFree(shape);
	};

	for(const WindowInfo &info : windows) {
		if(IsRecorder(info.pid) && !info.hidden && (info.desktop == ALL_DESKTOPS || (int) info.desktop == current))
			add(info.frame, SHADOW_MARGIN);
	}

	// our menus, tooltips and outlines have no frame and aren't in the window list
	Window root, parent, *children = NULL;
	unsigned int count = 0;
	if(XQueryTree(m_display, m_root, &root, &parent, &children, &count) && children != NULL) {
		for(unsigned int i = 0; i < count; ++i) {
			XWindowAttributes attributes;
			if(!XGetWindowAttributes(m_display, children[i], &attributes) || !attributes.override_redirect || attributes.map_state != IsViewable)
				continue;
			std::vector<unsigned long> pid = GetLongs(m_display, children[i], "_NET_WM_PID");
			if(!pid.empty() && IsRecorder(pid[0]))
				add(children[i], 0);
		}
		XFree(children);
	}

	return result;
}

void X11DesktopCompose::PaintBackground(Picture target, int x, int y, unsigned int width, unsigned int height) {
	std::vector<unsigned long> wallpaper = GetLongs(m_display, m_root, "_XROOTPMAP_ID");
	if(!wallpaper.empty() && wallpaper[0] != None) {
		Picture source = XRenderCreatePicture(m_display, wallpaper[0], XRenderFindVisualFormat(m_display, m_visual), 0, NULL);
		XRenderPictureAttributes attributes;
		attributes.repeat = RepeatNormal;
		XRenderChangePicture(m_display, source, CPRepeat, &attributes);
		XRenderComposite(m_display, PictOpSrc, source, None, target, x, y, 0, 0, 0, 0, width, height);
		XRenderFreePicture(m_display, source);
	} else {
		XRenderColor black = {0, 0, 0, 0xffff};
		XRenderFillRectangle(m_display, PictOpSrc, target, &black, 0, 0, width, height);
	}
}

void X11DesktopCompose::PaintWindow(Picture target, Window window, Window client, int x, int y) {
	XWindowAttributes attributes;
	if(!XGetWindowAttributes(m_display, window, &attributes) || attributes.map_state != IsViewable || attributes.c_class != InputOutput)
		return;
	XRenderPictFormat *format = XRenderFindVisualFormat(m_display, attributes.visual);
	if(format == NULL)
		return;
	Pixmap pixmap = XCompositeNameWindowPixmap(m_display, window);
	Picture source = XRenderCreatePicture(m_display, pixmap, format, 0, NULL);
	bool transparent = (format->type == PictTypeDirect && format->direct.alphaMask != 0);

	// the part of the window to copy, relative to the window itself
	int left = 0, top = 0;
	int right = attributes.width + 2 * attributes.border_width, bottom = attributes.height + 2 * attributes.border_width;

	// A frame is wider than what you see: its invisible resize borders would come out black.
	// What you see is the program's window plus the visible title bar and borders.
	if(client != None && client != window) {
		std::vector<unsigned long> extents = GetLongs(m_display, client, "_NET_FRAME_EXTENTS"); // left, right, top, bottom
		XWindowAttributes inner;
		Window child;
		int inner_x, inner_y;
		if(extents.size() >= 4 && XGetWindowAttributes(m_display, client, &inner) &&
		   XTranslateCoordinates(m_display, client, window, 0, 0, &inner_x, &inner_y, &child)) {
			left = std::max(left, inner_x - (int) extents[0]);
			top = std::max(top, inner_y - (int) extents[2]);
			right = std::min(right, inner_x + inner.width + (int) extents[1]);
			bottom = std::min(bottom, inner_y + inner.height + (int) extents[3]);
		}
	}

	if(right > left && bottom > top) {
		XRenderComposite(m_display, (transparent)? PictOpOver : PictOpSrc, source, None, target, left, top, 0, 0,
						 attributes.x - x + left, attributes.y - y + top, right - left, bottom - top);
	}
	XRenderFreePicture(m_display, source);
	XFreePixmap(m_display, pixmap);
}

Pixmap X11DesktopCompose::Capture(int x, int y, unsigned int width, unsigned int height, int home_desktop, bool hide_own, bool *away) {
	*away = false;
	if(home_desktop < 0 && !hide_own)
		return None;

	QuietErrors quiet(m_display);

	int current = CurrentDesktop(m_display);
	if(home_desktop >= 0 && current >= 0) {
		long long now = NowMs();
		if(current != home_desktop) {
			*away = true;
			m_hold_until = now + RETURN_HOLD_MS;
		} else if(now < m_hold_until) {
			*away = true;
		}
	}
	if(!*away && !hide_own)
		return None;

	std::vector<WindowInfo> windows = ListWindows();
	std::vector<XRectangle> patch;
	if(!*away) {
		patch = OwnRectangles(windows, current, x, y, width, height);
		if(patch.empty())
			return None;
	}
	int desktop = (*away)? home_desktop : current;

	if(m_pixmap == None || m_pixmap_width != width || m_pixmap_height != height) {
		if(m_pixmap != None)
			XFreePixmap(m_display, m_pixmap);
		m_pixmap = XCreatePixmap(m_display, m_root, width, height, m_depth);
		m_pixmap_width = width;
		m_pixmap_height = height;
	}

	if(!*away) {
		// start from the screen as it is, and only rebuild what the recorder covers
		XGCValues values;
		values.subwindow_mode = IncludeInferiors;
		GC gc = XCreateGC(m_display, m_pixmap, GCSubwindowMode, &values);
		XCopyArea(m_display, m_root, m_pixmap, gc, x, y, width, height, 0, 0);
		XFreeGC(m_display, gc);
	}

	Picture target = XRenderCreatePicture(m_display, m_pixmap, XRenderFindVisualFormat(m_display, m_visual), 0, NULL);
	if(!*away)
		XRenderSetPictureClipRectangles(m_display, target, 0, 0, patch.data(), patch.size());

	PaintBackground(target, x, y, width, height);
	for(const WindowInfo &info : windows) {
		if(info.hidden || (hide_own && IsRecorder(info.pid)))
			continue;
		if(info.desktop != ALL_DESKTOPS && (int) info.desktop != desktop)
			continue;
		PaintWindow(target, info.frame, info.client, x, y);
	}

	if(!*away) {
		// menus and tooltips of other programs sit on top of everything
		Window root, parent, *children = NULL;
		unsigned int count = 0;
		if(XQueryTree(m_display, m_root, &root, &parent, &children, &count) && children != NULL) {
			for(unsigned int i = 0; i < count; ++i) {
				XWindowAttributes attributes;
				if(!XGetWindowAttributes(m_display, children[i], &attributes) || !attributes.override_redirect || attributes.map_state != IsViewable)
					continue;
				std::vector<unsigned long> pid = GetLongs(m_display, children[i], "_NET_WM_PID");
				if(pid.empty() || !IsRecorder(pid[0]))
					PaintWindow(target, children[i], None, x, y);
			}
			XFree(children);
		}
	}

	XRenderFreePicture(m_display, target);
	return m_pixmap;
}
