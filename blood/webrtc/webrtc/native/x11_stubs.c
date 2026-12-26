/*
 * libwebrtc's PulseAudio device looks at the X11 keyboard to detect typing noise.
 * This package never opens that device, so these stand in for libX11 instead of
 * making every program depend on it. "No display" is an answer WebRTC handles.
 */
#include <stddef.h>

void *XOpenDisplay(const char *name) {
  (void)name;
  return NULL;
}
int XCloseDisplay(void *display) {
  (void)display;
  return 0;
}
int XQueryKeymap(void *display, char keys[32]) {
  (void)display;
  (void)keys;
  return 0;
}
