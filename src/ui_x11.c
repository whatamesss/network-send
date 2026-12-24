/* Copyright 2026 network-send contributors. SPDX-License-Identifier: MIT */

#include "config_atom.h"
#include "sender.h"

#include <lv2/atom/atom.h>
#include <lv2/atom/forge.h>
#include <lv2/atom/util.h>
#include <lv2/core/lv2.h>
#include <lv2/ui/ui.h>
#include <lv2/urid/urid.h>

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define UI_WIDTH 500
#define UI_HEIGHT 156

#define COLOR_BG 0x20242bUL
#define COLOR_FIELD 0x12151aUL
#define COLOR_BORDER 0x555b66UL
#define COLOR_FOCUS 0x7aa7ffUL
#define COLOR_TEXT 0xe6e9efUL
#define COLOR_DIM 0x8b929fUL
#define COLOR_OK 0x7bd88fUL
#define COLOR_WARN 0xffb86cUL
#define COLOR_BAD 0xff6b6bUL

typedef struct {
  LV2_URID_Map* map;
  LV2_Atom_Forge forge;
  LV2UI_Write_Function write;
  LV2UI_Controller controller;
  LV2UI_Resize* resize;

  uint32_t atom_Sequence;
  uint32_t atom_Object;
  uint32_t atom_String;
  uint32_t atom_Int;
  uint32_t atom_eventTransfer;
  uint32_t config_type;
  uint32_t config_host;
  uint32_t config_sink;
  uint32_t config_status;
  uint32_t config_request;

  Display* display;
  int screen;
  Window window;
  GC gc;
  XFontStruct* font;
  Atom wm_delete;

  char host[NS_SERVER_ADDRESS_MAX];
  char sink[NS_SINK_NAME_MAX];
  int status;
  int focused;
} NsUi;

static const LV2_Feature* find_feature(const LV2_Feature* const* features,
                                       const char*                uri) {
  if (!features) {
    return NULL;
  }
  for (size_t i = 0; features[i]; ++i) {
    if (features[i]->URI && strcmp(features[i]->URI, uri) == 0) {
      return features[i];
    }
  }
  return NULL;
}

static bool atom_string_value(const LV2_Atom* atom,
                              uint32_t        string_type,
                              char*           out,
                              size_t          out_size) {
  if (!atom || atom->type != string_type || atom->size == 0) {
    return false;
  }
  const char* const string = (const char*)LV2_ATOM_BODY_CONST(atom);
  if (string[atom->size - 1] != '\0') {
    return false;
  }
  const size_t length = strnlen(string, atom->size);
  if (length >= out_size) {
    return false;
  }
  memcpy(out, string, length);
  out[length] = '\0';
  return true;
}

static bool is_default_host(const char* host) {
  return host[0] == '\0' ||
         strcmp(host, NS_DEFAULT_SERVER_HOST) == 0 ||
         strcmp(host, NS_DEFAULT_SERVER_ADDRESS) == 0;
}

static void send_config(NsUi* ui, bool request_only) {
  uint8_t buffer[1024];
  lv2_atom_forge_set_buffer(&ui->forge, buffer, sizeof(buffer));

  LV2_Atom_Forge_Frame frame;
  LV2_Atom_Forge_Ref ref = lv2_atom_forge_object(
    &ui->forge, &frame, 0, ui->config_type);
  if (!ref) {
    return;
  }
  if (request_only) {
    lv2_atom_forge_key(&ui->forge, ui->config_request);
    lv2_atom_forge_int(&ui->forge, 1);
  } else {
    lv2_atom_forge_key(&ui->forge, ui->config_host);
    lv2_atom_forge_string(
      &ui->forge, ui->host, (uint32_t)strlen(ui->host));
    lv2_atom_forge_key(&ui->forge, ui->config_sink);
    const char* const sink =
      ui->sink[0] ? ui->sink : NS_DEFAULT_SINK_NAME;
    lv2_atom_forge_string(&ui->forge, sink, (uint32_t)strlen(sink));
  }
  lv2_atom_forge_pop(&ui->forge, &frame);

  const LV2_Atom* atom = lv2_atom_forge_deref(&ui->forge, ref);
  if (atom) {
    ui->write(ui->controller,
              NS_CONFIG_IN_PORT,
              lv2_atom_total_size(atom),
              ui->atom_eventTransfer,
              atom);
  }
}

static void draw_text(NsUi* ui, int x, int y, const char* text, unsigned long color) {
  XSetForeground(ui->display, ui->gc, color);
  XDrawString(ui->display, ui->window, ui->gc, x, y, text, (int)strlen(text));
}

static void draw_field(NsUi* ui,
                       int x,
                       int y,
                       int w,
                       int h,
                       const char* text,
                       const char* placeholder,
                       bool focused) {
  XSetForeground(ui->display, ui->gc, COLOR_FIELD);
  XFillRectangle(ui->display, ui->window, ui->gc,
                 (unsigned)x, (unsigned)y, (unsigned)w, (unsigned)h);
  XSetForeground(ui->display, ui->gc, focused ? COLOR_FOCUS : COLOR_BORDER);
  XDrawRectangle(ui->display, ui->window, ui->gc,
                 (unsigned)x, (unsigned)y, (unsigned)w, (unsigned)h);
  if (text[0] == '\0') {
    draw_text(ui, x + 6, y + h - 8, placeholder, COLOR_DIM);
  } else {
    draw_text(ui, x + 6, y + h - 8, text, COLOR_TEXT);
  }
}

static void redraw(NsUi* ui) {
  XSetForeground(ui->display, ui->gc, COLOR_BG);
  XFillRectangle(ui->display, ui->window, ui->gc,
                 0, 0, UI_WIDTH, UI_HEIGHT);

  draw_text(ui, 12, 28, "PulseAudio host:", COLOR_TEXT);
  draw_field(ui, 142, 10, 346, 26,
             ui->host, NS_DEFAULT_SERVER_HOST, ui->focused == 0);

  draw_text(ui, 12, 68, "Sink name:", COLOR_TEXT);
  draw_field(ui, 142, 50, 346, 26,
             ui->sink, NS_DEFAULT_SINK_NAME, ui->focused == 1);

  const char* const host =
    ui->host[0] ? ui->host : NS_DEFAULT_SERVER_HOST;
  char status[256];
  unsigned long color = COLOR_DIM;
  switch (ui->status) {
    case 2:
      snprintf(status, sizeof(status), "Connected to %s", host);
      color = COLOR_OK;
      break;
    case 1:
      snprintf(status, sizeof(status), "Connecting to %s...", host);
      color = COLOR_TEXT;
      break;
    case 3:
      snprintf(status, sizeof(status),
               "Warning: connection to %s failed or dropped; retrying...", host);
      color = COLOR_WARN;
      break;
    case 4:
      snprintf(status, sizeof(status),
               "Warning: cannot connect to %s; check host/IP and server", host);
      color = COLOR_BAD;
      break;
    case 0:
      snprintf(status, sizeof(status), "Disconnected");
      break;
    default:
      snprintf(status, sizeof(status), "Reading configuration...");
      break;
  }
  draw_text(ui, 12, 104, status, color);
  draw_text(ui, 12, 124,
            "Enter applies; Tab switches fields; Backspace deletes.", COLOR_DIM);
  XFlush(ui->display);
}

static void apply_config(NsUi* ui) {
  ui->status = 1;
  send_config(ui, false);
  redraw(ui);
}

static void edit_field(NsUi* ui, const char* text) {
  char* const destination = ui->focused == 0 ? ui->host : ui->sink;
  const size_t limit = ui->focused == 0
                         ? sizeof(ui->host)
                         : sizeof(ui->sink);
  if (text[0] == '\b') {
    const size_t length = strlen(destination);
    if (length > 0) {
      destination[length - 1] = '\0';
    }
    return;
  }
  if (text[0] < 32 || text[0] >= 127) {
    return;
  }
  const size_t length = strlen(destination);
  if (length + 1 < limit) {
    destination[length] = text[0];
    destination[length + 1] = '\0';
  }
}

static void handle_key(NsUi* ui, XKeyEvent* event) {
  char buffer[32];
  KeySym symbol = 0;
  const int length = XLookupString(event, buffer, sizeof(buffer), &symbol, NULL);
  (void)length;

  if (symbol == XK_Return || symbol == XK_KP_Enter) {
    apply_config(ui);
  } else if (symbol == XK_Tab || symbol == XK_ISO_Left_Tab) {
    ui->focused = ui->focused == 0 ? 1 : 0;
    redraw(ui);
  } else if (symbol == XK_BackSpace) {
    char backspace[2] = {'\b', '\0'};
    edit_field(ui, backspace);
    redraw(ui);
  } else if (length > 0 && buffer[0] >= 32 && buffer[0] < 127) {
    char text[2] = {buffer[0], '\0'};
    edit_field(ui, text);
    redraw(ui);
  }
}

static void handle_button(NsUi* ui, XButtonEvent* event) {
  if (event->button != Button1) {
    return;
  }
  if (event->y >= 10 && event->y < 36) {
    ui->focused = 0;
  } else if (event->y >= 50 && event->y < 76) {
    ui->focused = 1;
  }
  redraw(ui);
}

static void handle_config_atom(NsUi* ui,
                               uint32_t buffer_size,
                               const void* buffer) {
  if (!buffer || buffer_size < sizeof(LV2_Atom)) {
    return;
  }
  const LV2_Atom* atom = (const LV2_Atom*)buffer;
  if (atom->type != ui->atom_Object ||
      atom->size < sizeof(LV2_Atom_Object_Body) ||
      atom->size > buffer_size - sizeof(LV2_Atom)) {
    return;
  }
  const LV2_Atom_Object* object = (const LV2_Atom_Object*)atom;
  if (object->body.otype != ui->config_type) {
    return;
  }

  const LV2_Atom* host = NULL;
  const LV2_Atom* sink = NULL;
  const LV2_Atom* status = NULL;
  lv2_atom_object_get(object,
                      ui->config_host, &host,
                      ui->config_sink, &sink,
                      ui->config_status, &status,
                      0);

  char value[NS_SERVER_ADDRESS_MAX];
  if (atom_string_value(host, ui->atom_String, value, sizeof(value))) {
    if (is_default_host(value)) {
      ui->host[0] = '\0';
    } else {
      memcpy(ui->host, value, strlen(value) + 1);
    }
  }
  if (atom_string_value(sink, ui->atom_String, value, sizeof(ui->sink))) {
    memcpy(ui->sink, value, strlen(value) + 1);
  }
  if (status && status->type == ui->atom_Int &&
      status->size == sizeof(int32_t)) {
    int32_t value_int = 0;
    memcpy(&value_int, LV2_ATOM_BODY_CONST(status), sizeof(value_int));
    ui->status = value_int;
  }
  redraw(ui);
}

static void pump_events(NsUi* ui) {
  while (XPending(ui->display) > 0) {
    XEvent event;
    XNextEvent(ui->display, &event);
    switch (event.type) {
      case Expose:
        redraw(ui);
        break;
      case KeyPress:
        handle_key(ui, &event.xkey);
        break;
      case ButtonPress:
        handle_button(ui, &event.xbutton);
        break;
      case ClientMessage:
        if ((Atom)event.xclient.data.l[0] == ui->wm_delete) {
          ui->window = 0;
        }
        break;
      default:
        break;
    }
  }
}

static LV2UI_Handle ui_instantiate(const LV2UI_Descriptor*   descriptor,
                                   const char*               plugin_uri,
                                   const char*               bundle_path,
                                   LV2UI_Write_Function      write_function,
                                   LV2UI_Controller          controller,
                                   LV2UI_Widget*             widget,
                                   const LV2_Feature* const* features) {
  (void)descriptor;
  (void)plugin_uri;
  (void)bundle_path;
  *widget = NULL;

  const LV2_Feature* map_feature = find_feature(features, LV2_URID__map);
  if (!map_feature || !map_feature->data) {
    return NULL;
  }

  NsUi* ui = calloc(1, sizeof(*ui));
  if (!ui) {
    return NULL;
  }
  ui->map = (LV2_URID_Map*)map_feature->data;
  ui->write = write_function;
  ui->controller = controller;
  ui->status = -1;
  ui->focused = 0;

  ui->atom_Sequence = ui->map->map(ui->map->handle, LV2_ATOM__Sequence);
  ui->atom_Object = ui->map->map(ui->map->handle, LV2_ATOM__Object);
  ui->atom_String = ui->map->map(ui->map->handle, LV2_ATOM__String);
  ui->atom_Int = ui->map->map(ui->map->handle, LV2_ATOM__Int);
  ui->atom_eventTransfer =
    ui->map->map(ui->map->handle, LV2_ATOM__eventTransfer);
  ui->config_type = ui->map->map(ui->map->handle, NS_CONFIG_URI);
  ui->config_host = ui->map->map(ui->map->handle, NS_CONFIG_HOST_URI);
  ui->config_sink = ui->map->map(ui->map->handle, NS_CONFIG_SINK_URI);
  ui->config_status = ui->map->map(ui->map->handle, NS_CONFIG_STATUS_URI);
  ui->config_request = ui->map->map(ui->map->handle, NS_CONFIG_REQUEST_URI);
  if (!ui->atom_Sequence || !ui->atom_Object || !ui->atom_String ||
      !ui->atom_Int || !ui->atom_eventTransfer || !ui->config_type ||
      !ui->config_host || !ui->config_sink || !ui->config_status ||
      !ui->config_request) {
    free(ui);
    return NULL;
  }
  lv2_atom_forge_init(&ui->forge, ui->map);

  const LV2_Feature* resize_feature = find_feature(features, LV2_UI__resize);
  if (resize_feature && resize_feature->data) {
    ui->resize = (LV2UI_Resize*)resize_feature->data;
  }

  ui->display = XOpenDisplay(NULL);
  if (!ui->display) {
    free(ui);
    return NULL;
  }
  ui->screen = DefaultScreen(ui->display);
  Window parent = RootWindow(ui->display, ui->screen);
  const LV2_Feature* parent_feature =
    find_feature(features, LV2_UI__parent);
  if (parent_feature && parent_feature->data) {
    parent = (Window)(intptr_t)parent_feature->data;
  }

  ui->window = XCreateSimpleWindow(ui->display,
                                   parent,
                                   0, 0,
                                   UI_WIDTH, UI_HEIGHT,
                                   0,
                                   COLOR_BG,
                                   COLOR_BG);
  ui->gc = XCreateGC(ui->display, ui->window, 0, NULL);
  ui->font = XLoadQueryFont(ui->display, "fixed");
  if (!ui->font) {
    ui->font = XLoadQueryFont(ui->display, "6x13");
  }
  if (ui->font) {
    XSetFont(ui->display, ui->gc, ui->font->fid);
  }
  ui->wm_delete = XInternAtom(ui->display, "WM_DELETE_WINDOW", False);
  XSetWMProtocols(ui->display, ui->window, &ui->wm_delete, 1);

  XSizeHints hints;
  memset(&hints, 0, sizeof(hints));
  hints.flags = PMinSize | PMaxSize | PBaseSize | USSize;
  hints.min_width = hints.max_width = hints.base_width =
    hints.width = UI_WIDTH;
  hints.min_height = hints.max_height = hints.base_height =
    hints.height = UI_HEIGHT;
  XSetWMNormalHints(ui->display, ui->window, &hints);
  XStoreName(ui->display, ui->window, "Network Send");
  XSelectInput(ui->display, ui->window,
               ExposureMask | KeyPressMask | ButtonPressMask |
                 StructureNotifyMask);

  if (ui->resize) {
    ui->resize->ui_resize(ui->resize->handle, UI_WIDTH, UI_HEIGHT);
  }

  XMapWindow(ui->display, ui->window);
  XFlush(ui->display);
  *widget = (LV2UI_Widget)(intptr_t)ui->window;

  send_config(ui, true);
  redraw(ui);
  return ui;
}

static void ui_cleanup(LV2UI_Handle handle) {
  NsUi* ui = handle;
  if (!ui) {
    return;
  }
  if (ui->font) {
    XFreeFont(ui->display, ui->font);
  }
  if (ui->gc) {
    XFreeGC(ui->display, ui->gc);
  }
  if (ui->window) {
    XDestroyWindow(ui->display, ui->window);
  }
  if (ui->display) {
    XCloseDisplay(ui->display);
  }
  free(ui);
}

static void ui_port_event(LV2UI_Handle handle,
                          uint32_t     port_index,
                          uint32_t     buffer_size,
                          uint32_t     format,
                          const void*  buffer) {
  NsUi* ui = handle;
  if (!ui || !buffer) {
    return;
  }
  if (port_index == NS_CONFIG_OUT_PORT && format == ui->atom_eventTransfer) {
    handle_config_atom(ui, buffer_size, buffer);
  } else if (port_index == 8 && format == 0 &&
             buffer_size == sizeof(float)) {
    const float value = *(const float*)buffer;
    ui->status = (int)(value >= 0.0f ? value + 0.5f : value - 0.5f);
    redraw(ui);
  }
}

static int ui_idle(LV2UI_Handle handle) {
  NsUi* ui = handle;
  if (!ui) {
    return 1;
  }
  pump_events(ui);
  return ui->window ? 0 : 1;
}

static const LV2UI_Idle_Interface idle_interface = {
  .idle = ui_idle,
};

static const void* ui_extension_data(const char* uri) {
  if (strcmp(uri, LV2_UI__idleInterface) == 0) {
    return &idle_interface;
  }
  return NULL;
}

static const LV2UI_Descriptor ui_descriptor = {
  .URI = NS_URI_PREFIX "ui",
  .instantiate = ui_instantiate,
  .cleanup = ui_cleanup,
  .port_event = ui_port_event,
  .extension_data = ui_extension_data,
};

LV2_SYMBOL_EXPORT const LV2UI_Descriptor* lv2ui_descriptor(uint32_t index) {
  return index == 0 ? &ui_descriptor : NULL;
}
