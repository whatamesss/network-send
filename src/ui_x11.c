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

#define UI_WIDTH 560
#define UI_HEIGHT 240

#define COLOR_BG 0x20242bUL
#define COLOR_FIELD 0x12151aUL
#define COLOR_BORDER 0x555b66UL
#define COLOR_FOCUS 0x7aa7ffUL
#define COLOR_TEXT 0xe6e9efUL
#define COLOR_DIM 0x8b929fUL
#define COLOR_OK 0x7bd88fUL
#define COLOR_WARN 0xffb86cUL
#define COLOR_BAD 0xff6b6bUL
#define COLOR_TRACK 0x39404bUL
#define COLOR_FILL 0x5f87c9UL
#define COLOR_TOGGLE 0x3a6f4bUL

enum {
  UI_PORT_BUFFER_MS = 4,
  UI_PORT_GAIN_DB = 5,
  UI_PORT_MUTE = 6,
  UI_PORT_AUTO_RECONNECT = 7,
  UI_PORT_CONNECTION_STATUS = 8,
  UI_PORT_DROPOUT_COUNT = 9,
};

enum {
  DRAG_NONE = 0,
  DRAG_GAIN = 1,
  DRAG_BUFFER = 2,
};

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
  int dragging;

  float buffer_ms;
  float gain_db;
  bool mute;
  bool auto_reconnect;
  float dropout_count;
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

static void send_control(NsUi* ui, uint32_t port, float value) {
  ui->write(ui->controller, port, sizeof(float), 0, &value);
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

static void draw_text(NsUi* ui,
                      int x,
                      int y,
                      const char* text,
                      unsigned long color) {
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

static float clamp_float(float value, float minimum, float maximum) {
  if (value < minimum) {
    return minimum;
  }
  if (value > maximum) {
    return maximum;
  }
  return value;
}

static float slider_value(float x,
                          int track_x,
                          int track_w,
                          float minimum,
                          float maximum) {
  float fraction = (x - (float)track_x) / (float)track_w;
  fraction = clamp_float(fraction, 0.0f, 1.0f);
  return minimum + fraction * (maximum - minimum);
}

static void draw_slider(NsUi* ui,
                        int track_x,
                        int track_y,
                        int track_w,
                        float value,
                        float minimum,
                        float maximum) {
  const int h = 6;
  XSetForeground(ui->display, ui->gc, COLOR_TRACK);
  XFillRectangle(ui->display, ui->window, ui->gc,
                 (unsigned)track_x, (unsigned)track_y,
                 (unsigned)track_w, (unsigned)h);
  const float fraction =
    clamp_float((value - minimum) / (maximum - minimum), 0.0f, 1.0f);
  const int filled = (int)(fraction * (float)track_w + 0.5f);
  if (filled > 0) {
    XSetForeground(ui->display, ui->gc, COLOR_FILL);
    XFillRectangle(ui->display, ui->window, ui->gc,
                   (unsigned)track_x, (unsigned)track_y,
                   (unsigned)filled, (unsigned)h);
  }
  const int thumb_x = track_x + (int)(fraction * (float)track_w + 0.5f);
  XSetForeground(ui->display, ui->gc, COLOR_TEXT);
  XFillRectangle(ui->display, ui->window, ui->gc,
                 (unsigned)(thumb_x - 3), (unsigned)(track_y - 4), 7, 14);
}

static void draw_toggle(NsUi* ui,
                        int x,
                        int y,
                        int w,
                        int h,
                        const char* label,
                        bool enabled) {
  XSetForeground(ui->display, ui->gc,
                 enabled ? COLOR_TOGGLE : COLOR_FIELD);
  XFillRectangle(ui->display, ui->window, ui->gc,
                 (unsigned)x, (unsigned)y, (unsigned)w, (unsigned)h);
  XSetForeground(ui->display, ui->gc, COLOR_BORDER);
  XDrawRectangle(ui->display, ui->window, ui->gc,
                 (unsigned)x, (unsigned)y, (unsigned)w, (unsigned)h);
  draw_text(ui, x + 8, y + h - 7, label,
            enabled ? COLOR_TEXT : COLOR_DIM);
}

static void redraw(NsUi* ui) {
  XSetForeground(ui->display, ui->gc, COLOR_BG);
  XFillRectangle(ui->display, ui->window, ui->gc,
                 0, 0, UI_WIDTH, UI_HEIGHT);

  draw_text(ui, 12, 28, "PulseAudio host:", COLOR_TEXT);
  draw_field(ui, 142, 10, 406, 26,
             ui->host, NS_DEFAULT_SERVER_HOST, ui->focused == 0);

  draw_text(ui, 12, 66, "Sink name:", COLOR_TEXT);
  draw_field(ui, 142, 48, 406, 26,
             ui->sink, NS_DEFAULT_SINK_NAME, ui->focused == 1);

  char value[64];
  draw_text(ui, 12, 104, "Output gain (dB)", COLOR_TEXT);
  draw_slider(ui, 150, 98, 330, ui->gain_db, -60.0f, 12.0f);
  snprintf(value, sizeof(value), "%.1f", ui->gain_db);
  draw_text(ui, 492, 104, value, COLOR_TEXT);

  draw_text(ui, 12, 136, "Sender ring buffer (ms)", COLOR_TEXT);
  draw_slider(ui, 150, 130, 330, ui->buffer_ms, 20.0f, 2000.0f);
  snprintf(value, sizeof(value), "%.0f", ui->buffer_ms);
  draw_text(ui, 492, 136, value, COLOR_TEXT);

  draw_toggle(ui, 12, 150, 86, 24, "Mute", ui->mute);
  draw_toggle(ui, 112, 150, 150, 24,
              "Auto reconnect", ui->auto_reconnect);
  snprintf(value, sizeof(value), "Dropouts: %.0f", ui->dropout_count);
  draw_text(ui, 282, 167, value, COLOR_DIM);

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
  draw_text(ui, 12, 200, status, color);
  draw_text(ui, 12, 224,
            "Enter applies host/sink; drag sliders; click toggles.", COLOR_DIM);
  XFlush(ui->display);
}

static void apply_config(NsUi* ui) {
  ui->status = 1;
  send_config(ui, false);
  redraw(ui);
}

static void edit_field(NsUi* ui, char character) {
  char* const destination = ui->focused == 0 ? ui->host : ui->sink;
  const size_t limit = ui->focused == 0
                         ? sizeof(ui->host)
                         : sizeof(ui->sink);
  if (character == '\b') {
    const size_t length = strlen(destination);
    if (length > 0) {
      destination[length - 1] = '\0';
    }
    return;
  }
  if (character < 32 || character >= 127) {
    return;
  }
  const size_t length = strlen(destination);
  if (length + 1 < limit) {
    destination[length] = character;
    destination[length + 1] = '\0';
  }
}

static void handle_key(NsUi* ui, XKeyEvent* event) {
  char buffer[32];
  KeySym symbol = 0;
  const int length = XLookupString(event, buffer, sizeof(buffer), &symbol, NULL);

  if (symbol == XK_Return || symbol == XK_KP_Enter) {
    apply_config(ui);
  } else if (symbol == XK_Tab || symbol == XK_ISO_Left_Tab) {
    ui->focused = ui->focused == 0 ? 1 : 0;
    redraw(ui);
  } else if (symbol == XK_BackSpace) {
    edit_field(ui, '\b');
    redraw(ui);
  } else if (length > 0 && buffer[0] >= 32 && buffer[0] < 127) {
    edit_field(ui, buffer[0]);
    redraw(ui);
  }
}

static bool in_rect(int x, int y, int rx, int ry, int rw, int rh) {
  return x >= rx && x < rx + rw && y >= ry && y < ry + rh;
}

static void update_gain_from_x(NsUi* ui, int x) {
  const float value = slider_value((float)x, 150, 330, -60.0f, 12.0f);
  const float rounded = (float)((int)(value * 10.0f +
                                      (value >= 0.0f ? 0.5f : -0.5f))) / 10.0f;
  const float clamped = clamp_float(rounded, -60.0f, 12.0f);
  if (clamped != ui->gain_db) {
    ui->gain_db = clamped;
    send_control(ui, UI_PORT_GAIN_DB, clamped);
  }
  redraw(ui);
}

static void update_buffer_from_x(NsUi* ui, int x) {
  const float value = slider_value((float)x, 150, 330, 20.0f, 2000.0f);
  const float rounded = (float)((int)(value + 0.5f));
  const float clamped = clamp_float(rounded, 20.0f, 2000.0f);
  if (clamped != ui->buffer_ms) {
    ui->buffer_ms = clamped;
    send_control(ui, UI_PORT_BUFFER_MS, clamped);
  }
  redraw(ui);
}

static void handle_button_press(NsUi* ui, XButtonEvent* event) {
  if (event->button != Button1) {
    return;
  }
  if (in_rect(event->x, event->y, 142, 10, 406, 26)) {
    ui->focused = 0;
    redraw(ui);
  } else if (in_rect(event->x, event->y, 142, 48, 406, 26)) {
    ui->focused = 1;
    redraw(ui);
  } else if (in_rect(event->x, event->y, 140, 88, 356, 28)) {
    ui->dragging = DRAG_GAIN;
    update_gain_from_x(ui, event->x);
  } else if (in_rect(event->x, event->y, 140, 120, 356, 28)) {
    ui->dragging = DRAG_BUFFER;
    update_buffer_from_x(ui, event->x);
  } else if (in_rect(event->x, event->y, 12, 150, 86, 24)) {
    ui->mute = !ui->mute;
    send_control(ui, UI_PORT_MUTE, ui->mute ? 1.0f : 0.0f);
    redraw(ui);
  } else if (in_rect(event->x, event->y, 112, 150, 150, 24)) {
    ui->auto_reconnect = !ui->auto_reconnect;
    send_control(ui, UI_PORT_AUTO_RECONNECT,
                 ui->auto_reconnect ? 1.0f : 0.0f);
    redraw(ui);
  }
}

static void handle_motion(NsUi* ui, XMotionEvent* event) {
  if (ui->dragging == DRAG_GAIN) {
    update_gain_from_x(ui, event->x);
  } else if (ui->dragging == DRAG_BUFFER) {
    update_buffer_from_x(ui, event->x);
  }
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
        handle_button_press(ui, &event.xbutton);
        break;
      case ButtonRelease:
        ui->dragging = DRAG_NONE;
        break;
      case MotionNotify:
        handle_motion(ui, &event.xmotion);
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
  ui->dragging = DRAG_NONE;
  ui->buffer_ms = 200.0f;
  ui->gain_db = 0.0f;
  ui->mute = false;
  ui->auto_reconnect = true;
  ui->dropout_count = 0.0f;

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
                 ButtonReleaseMask | Button1MotionMask |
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
    return;
  }
  if (format != 0 || buffer_size != sizeof(float)) {
    return;
  }

  const float value = *(const float*)buffer;
  switch (port_index) {
    case UI_PORT_BUFFER_MS:
      if (ui->dragging != DRAG_BUFFER) {
        ui->buffer_ms = clamp_float(value, 20.0f, 2000.0f);
      }
      break;
    case UI_PORT_GAIN_DB:
      if (ui->dragging != DRAG_GAIN) {
        ui->gain_db = clamp_float(value, -60.0f, 12.0f);
      }
      break;
    case UI_PORT_MUTE:
      ui->mute = value >= 0.5f;
      break;
    case UI_PORT_AUTO_RECONNECT:
      ui->auto_reconnect = value >= 0.5f;
      break;
    case UI_PORT_CONNECTION_STATUS:
      ui->status = (int)(value >= 0.0f ? value + 0.5f : value - 0.5f);
      break;
    case UI_PORT_DROPOUT_COUNT:
      ui->dropout_count = value;
      break;
    default:
      return;
  }
  redraw(ui);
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
