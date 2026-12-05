#if defined(__linux__)
#define LR_GTK_TRANSFORM_HOOK 1
#endif
#include "gtk_transform_fix.hpp"

import huxerui;
import literouter.desktop;

#if defined(_WIN32) && defined(_MSC_VER)
#pragma comment(linker, "/subsystem:windows")
#pragma comment(linker, "/entry:mainCRTStartup")
#endif

int main(int argc, char** argv) {
  // -1 means "the window still has to run"; anything else is a finished
  // headless action (--help, --autostart-status, a listener that could not
  // bind) and the process exits with that code without opening a window.
  if (const int early = configureDesktop(argc, argv); early >= 0) return early;
  const int code = huxerui::RunApplication();
  // Stops the gateway, if this process started one. Ordered after
  // RunApplication so the listener outlives every window: closing the window
  // is a UI gesture, not a network outage.
  shutdownDesktop();
  return code;
}
