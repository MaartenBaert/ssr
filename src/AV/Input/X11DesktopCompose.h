/*
This file is part of a modified version of SimpleScreenRecorder (added December 2026).

It is free software: you can redistribute it and/or modify it under the terms of the
GNU General Public License as published by the Free Software Foundation, either
version 3 of the License, or (at your option) any later version.
It is distributed WITHOUT ANY WARRANTY. See the GNU General Public License.
*/

#pragma once

#include <X11/Xlib.h>
#include <X11/extensions/Xrender.h>

#include <string>
#include <vector>

/*
Rebuilds a picture of part of the screen from the windows themselves, for two cases:
- you are looking at another desktop than the one being recorded ("home" desktop);
- the recorder's own windows cover part of the recorded area and should be left out.

This relies on the window manager keeping windows of other desktops mapped and drawn,
which Cinnamon does. It uses only Xlib, XComposite, XRender and XShape.
*/
class X11DesktopCompose {

private:
	struct WindowInfo {
		Window frame;       // the direct child of the root window
		Window client;      // the program's own window inside it
		unsigned long pid;
		unsigned long desktop;
		bool hidden;        // minimized
	};

private:
	Display *m_display;
	Window m_root;
	int m_depth;
	Visual *m_visual;
	unsigned long m_own_pid;
	std::string m_own_name; // the program name, to know other copies of this recorder
	Pixmap m_pixmap;
	unsigned int m_pixmap_width, m_pixmap_height;
	long long m_hold_until;

public:
	X11DesktopCompose(Display *display, unsigned long own_pid);
	~X11DesktopCompose();

	// Returns the desktop that is on screen now, or -1 if the window manager doesn't say.
	static int CurrentDesktop(Display *display);

	// Returns a pixmap of size width x height holding the picture for the given screen
	// rectangle, or None if the screen itself can be captured as it is.
	// home_desktop: the desktop to stay on, or -1 to follow what is on screen.
	// hide_own: leave the windows of this recorder, and of other copies of it, out of the picture.
	// away: set to true if the home desktop is not the one on screen.
	Pixmap Capture(int x, int y, unsigned int width, unsigned int height, int home_desktop, bool hide_own, bool *away);

private:
	bool IsRecorder(unsigned long pid);
	std::vector<WindowInfo> ListWindows();
	std::vector<XRectangle> OwnRectangles(const std::vector<WindowInfo> &windows, int current, int x, int y, unsigned int width, unsigned int height);
	void PaintBackground(Picture target, int x, int y, unsigned int width, unsigned int height);
	void PaintWindow(Picture target, Window window, Window client, int x, int y);

};
