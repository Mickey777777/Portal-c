/*
 * game.h - level data and the deterministic first-person rift simulation.
 *
 * The world is a grid of cells seen from above (x to the right, y down).
 * Walls are WALL_H tall.  Rifts (portals) sit on one face of a wall cell.
 */
#ifndef RIFT_GAME_H
#define RIFT_GAME_H

#include "common.h"

#define LV_MAX_W    64
#define LV_MAX_H    48
#define MAX_CUBES   8
#define MAX_BUTTONS 32

#define WALL_H   2.0f  /* wall / ceiling height              */
#define EYE_H    0.6f  /* camera height above the player's z */
#define PLAYER_R 0.22f
#define CUBE_R   0.22f

enum {
    T_EMPTY,
    T_WALL,   /* '#'  rift-able white panels       */
    T_METAL,  /* 'X'  dark metal, rifts fizzle      */
    T_MESH,   /* ':'  grate: blocks you, not shots  */
    T_ACID,   /* '~'  deadly floor                  */
    T_EXIT,   /* 'E'  exit door (touch it)          */
    T_BUTTON, /* '_'  floor button                  */
    T_DOOR,   /* 'D'  opens while all buttons down  */
    T_PAD_N,  /* '^'  launch pad, flings north      */
    T_PAD_E,  /* '>'                                */
    T_PAD_S,  /* 'v'                                */
    T_PAD_W,  /* '<'                                */
    T_COIN,   /* '*'  optional collectible          */
    T_COUNT
};

typedef struct {
    char name[64];
    char hint[192];
    int par;   /* seconds */
    int w, h;
    uint8_t t[LV_MAX_H][LV_MAX_W];
    int sx, sy, sface; /* start cell, facing 0=E 1=S 2=W 3=N */
    int ncube, cx[MAX_CUBES], cy[MAX_CUBES];
} Level;

typedef struct {
    bool on;
    int x, y;   /* wall cell carrying the rift */
    int nx, ny; /* outward normal of the face  */
} Portal;

typedef struct {
    float x, y, z, vz;
    bool alive, held;
    int sx, sy, respawn;
} Cube;

enum {
    IN_FWD = 1 << 0,
    IN_BACK = 1 << 1,
    IN_LEFT = 1 << 2,  /* strafe */
    IN_RIGHT = 1 << 3,
    IN_TURN_L = 1 << 4,
    IN_TURN_R = 1 << 5,
    IN_JUMP = 1 << 6,
    IN_FIRE_A = 1 << 7,
    IN_FIRE_B = 1 << 8,
    IN_USE = 1 << 9,
    IN_CLEAR = 1 << 10,
    IN_LOOK_UP = 1 << 11,
    IN_LOOK_DOWN = 1 << 12,
    IN_SPRINT = 1 << 13,
};

typedef struct {
    uint16_t btn;
    bool has_aim;
    float aim;   /* absolute yaw (mouse look), radians   */
    float pitch; /* absolute pitch with has_aim, + = up  */
} TickInput;

enum {
    FX_TELEPORT = 1 << 0,
    FX_DIE = 1 << 1,
    FX_SHOT_OK = 1 << 2,
    FX_SHOT_FAIL = 1 << 3,
    FX_COIN = 1 << 4,
    FX_PAD = 1 << 5,
    FX_WIN = 1 << 6,
    FX_DOOR = 1 << 7,
    FX_CUBE_LOST = 1 << 8,
    FX_JUMP = 1 << 9,
    FX_PICK = 1 << 10,
    FX_DROP = 1 << 11,
};

typedef struct {
    Level lv;
    uint8_t t[LV_MAX_H][LV_MAX_W]; /* live tiles (coins disappear) */
    float px, py, pz;              /* player feet position */
    float vx, vy, vz;
    float yaw;                     /* 0 = east, +pi/2 = south */
    float pitch;                   /* look up (+) / down (-)   */
    bool ground;
    float walk;                    /* head-bob phase */
    Cube cube[MAX_CUBES];
    int ncube, held;
    Portal p[2];                   /* 0 = blue, 1 = orange */
    uint32_t tick, win_tick;
    int jump_buf, deaths, shots, coins, coins_total;
    int nbtn, btn_x[MAX_BUTTONS], btn_y[MAX_BUTTONS];
    bool doors_open, won;
    int dead, fx;
    float shot_x, shot_y, shot_z;  /* last impact point */
    int shot_life, shot_who;
    bool shot_ok;
} Game;

void  game_init(Game *g, const Level *lv);
void  game_tick(Game *g, const TickInput *in);
int   game_tile(const Game *g, int x, int y);
bool  game_solid(const Game *g, int x, int y);
bool  game_linked(const Game *g);
int   game_portal_face(const Game *g, int x, int y, int nx, int ny);
void  game_face_center(const Portal *p, float *cx, float *cy);
void  game_portal_xform(const Game *g, int from, float *x, float *y, float *dx, float *dy);
float game_portal_angle(const Game *g, int from);
bool  game_button_down(const Game *g, int x, int y);
bool  game_trace_shot(const Game *g, float ox, float oy, float oz, float yaw, float pitch,
                      int *hx, int *hy, int *nx, int *ny, float *ix, float *iy, float *iz);
void  game_held_pos(const Game *g, float *x, float *y);

#endif
