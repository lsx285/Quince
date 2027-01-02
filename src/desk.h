#pragma once
#include <stdint.h>

enum { DESK_ROOM = 128, DESK_MAIN = 1, DESK_HIDDEN = 2, DESK_BAR = 4, CURSOR_ROOM = 96 };
enum { DESK_CLOSE, DESK_MINIMIZE, DESK_ZOOM };
typedef enum { ORDER_FOCUS, ORDER_BOUNDS, ORDER_CLOSE, ORDER_HIDE, ORDER_SHOW, ORDER_CURSOR, ORDER_THEME } OrderKind;

typedef struct {
    uint32_t id, parent, pid, flags;
    int32_t level, x, y, width, height;
    int16_t button[3][4];
    char title[96];
} DeskWindow;

typedef struct {
    uint32_t id, surface;
} DeskFrame;

typedef struct {
    uint32_t seed, width, height;
    int32_t x, y;
    uint32_t pixels[CURSOR_ROOM * CURSOR_ROOM];
} DeskCursor;

typedef struct {
    uint32_t link, reveal;
    char path[1024];
} DeskShow;

typedef struct {
    uint32_t kind, id;
    int32_t x, y, width, height;
} DeskOrder;
