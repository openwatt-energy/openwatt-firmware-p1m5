#ifndef WEB_UI_H
#define WEB_UI_H

#include "config.h"

#define WEB_UI_LOGO \
  "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 48 48\" class=\"h-10 w-10\">" \
  "<defs><linearGradient id=\"owGrad\" x1=\"0\" y1=\"0\" x2=\"1\" y2=\"1\">" \
  "<stop offset=\"0\" style=\"stop-color:var(--primary);stop-opacity:1\" />" \
  "<stop offset=\"1\" style=\"stop-color:var(--accent);stop-opacity:1\" /></linearGradient></defs>" \
  "<circle cx=\"24\" cy=\"24\" r=\"22\" fill=\"url(#owGrad)\" />" \
  "<path fill=\"white\" d=\"M28 12l-12 16h8l-4 12 16-20h-8l4-12z\" /></svg>"

#define WEB_UI_THEME_CSS \
  "<style>:root{--primary:" THEME_PRIMARY ";--bg:" THEME_BACKGROUND \
  ";--text:" THEME_TEXT ";--accent:" THEME_ACCENT ";}</style>"

#endif
