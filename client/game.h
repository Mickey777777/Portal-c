/*
 * game.h - level data and the deterministic first-person rift simulation.
 *
 * The world is a grid of cells seen from above (x to the right, y down).
 * Walls are WALL_H tall.  Rifts (portals) sit on one face of a wall cell, or
 * on the floor or the ceiling of an open cell that has a white panel there.
 *
 * In a co-op game every player runs this simulation for their own body; the
 * partner is a second figure (Peer) whose position, rifts and cubes arrive
 * over the network (coop.c) and take part in the world: it presses buttons,
 * keeps doors open and its rifts can be walked through.
 */
#ifndef RIFT_GAME_H
#define RIFT_GAME_H

#include "common.h"

#define LV_MAX_W    64
#define LV_MAX_H    48
#define MAX_CUBES   8
#define MAX_BUTTONS 32
#define MAX_PORTALS 4 /* 0,1 = yours (blue, orange)   2,3 = your partner's; k ^ 1 is the other end */
#define NCHAN       3 /* button / door colours */
#define MAX_EYES    4 /* eye plates of a level (each has a paint colour of its own) */

#define WALL_H   2.0f  /* wall / ceiling height              */
#define EYE_H    0.6f  /* camera height above the player's z */
#define PITCH_MAX 1.0f /* how far you can look up / down, radians */
#define PLAYER_R 0.22f
#define CUBE_R   0.22f
#define RIFT_ZC  0.92f /* height of the middle of a rift on a wall             */
#define RIFT_R   0.42f /* radius of a rift on a floor or a ceiling (round, mid-cell) */

/* A perspective cube ('P') has no size of its own: carried, it keeps the size
 * it has on its carrier's screen, so it is as big as it is far away (game.c).
 * Its half-width is CUBE_R * size. */
#define CUBE_SIZE_MIN 0.25f
#define CUBE_SIZE_MAX (WALL_H * 0.5f / CUBE_R) /* as tall as the room */
#define HEAVY_SIZE    2.5f                     /* what a heavy button asks for */
#define PLUG_MIN      0.40f                    /* half-width of a cube that fills a gap in the floor: at least ... */
#define PLUG_MAX      0.58f                    /* ... and at most (a gap is one cell, half-width 0.5) */
/* A rift sticks to a side of a perspective cube that is big enough, and goes
 * where the cube goes.  It is an oval as wide and as tall as the side allows. */
#define RIFT_CUBE_MIN 0.50f                    /* half-width of the smallest cube that takes a rift */
#define RIFT_CUBE_A   0.62f                    /* half-width of the oval, in half-widths of the cube */
#define RIFT_CUBE_ZR  0.86f                    /* ... and its half-height */

enum {
    T_EMPTY,
    T_WALL,    /* '#'  rift-able white panels            */
    T_METAL,   /* 'X'  dark metal, rifts fizzle           */
    T_MESH,    /* ':'  grate: blocks you, not shots       */
    T_ACID,    /* '~'  deadly floor                       */
    T_EXIT,    /* 'E'  exit door (touch it)               */
    T_BUTTON,  /* '_'  floor button, red                  */
    T_DOOR,    /* 'D'  orange door: open while every red button is down */
    T_PAD_N,   /* '^'  launch pad, flings north           */
    T_PAD_E,   /* '>'                                     */
    T_PAD_S,   /* 'v'                                     */
    T_PAD_W,   /* '<'                                     */
    T_COIN,    /* '*'  optional collectible               */
    T_BUTTON2, /* 'c'  cyan button                        */
    T_DOOR2,   /* 'C'  cyan door                          */
    T_BUTTON3, /* 'y'  yellow button                      */
    T_DOOR3,   /* 'Y'  yellow door                        */
    T_BRIDGE,  /* 'H'  bridge over acid: two halves that only meet while a window is squeezed */
    T_CLAMP,   /* 'W'  clamp plate: whoever stands on it moves the bridges with their window  */
    T_FLOOR_W, /* 'o'  white floor panel: takes a rift      */
    T_CEIL_W,  /* 'u'  white ceiling panel above a plain floor */
    T_SHAFT,   /* 'O'  white floor and white ceiling        */
    T_PAD_UP,  /* 'A'  launch pad straight up; the ceiling above it is white */
    T_EYE,     /* 'I'  eye plate: seen from its middle, the paint scattered over the walls is one picture */
    T_HEAVY,   /* 'k'  heavy button, red: only a big perspective cube presses it */
    T_PIT,     /* 'g'  a gap in the floor, one cell big: deadly - until a perspective cube that fits fills it */
    T_PLUG,    /*      a gap with such a cube in it: floor again, and white (never in a level file) */
    T_COUNT
};

/* can the floor / the ceiling of this cell take a rift? */
static inline bool tile_white_floor(int t)
{
    return t == T_FLOOR_W || t == T_SHAFT || t == T_PLUG;
}

static inline bool tile_white_ceil(int t)
{
    return t == T_CEIL_W || t == T_SHAFT || t == T_PAD_UP;
}

/* colour channel of a button / door tile, or -1 */
static inline int tile_button(int t)
{
    return t == T_BUTTON || t == T_HEAVY ? 0 : t == T_BUTTON2 ? 1 : t == T_BUTTON3 ? 2 : -1;
}

static inline int tile_door(int t)
{
    return t == T_DOOR ? 0 : t == T_DOOR2 ? 1 : t == T_DOOR3 ? 2 : -1;
}

typedef struct {
    char name[64];
    char hint[192];
    int par;   /* seconds */
    int w, h;
    uint8_t t[LV_MAX_H][LV_MAX_W];
    int sx, sy, sface; /* start cell, facing 0=E 1=S 2=W 3=N */
    bool two;          /* has a start of its own for the second player ('T') */
    int tx, ty, tface;
    int ncube, cx[MAX_CUBES], cy[MAX_CUBES];
    uint8_t ckind[MAX_CUBES]; /* 0 = a crate ('B'), 1 = a perspective cube ('P') */
} Level;

typedef struct { /* an eye plate, and the way its picture is looked at from it */
    int x, y;
    float dx, dy; /* unit vector: towards the middle of the bridges */
} Eye;

typedef struct {
    bool on;
    int x, y;   /* wall cell carrying the rift (floor / ceiling: the open cell) */
    int nx, ny; /* outward normal of the face  */
    int nz;     /* +1 on the floor of the cell, -1 on its ceiling, 0 on a wall  */
    int ux, uy; /* floor / ceiling: which way its top points (the way it was shot) */
    int cube;   /* 1 + the perspective cube it is on (0: on the level).  Then nx, ny is the normal
                 * of one of the cube's four sides in the cube's own frame, and x, y is no cell. */
} Portal;

#define RIFT_NO_CELL (-9) /* x and y of a rift on a cube */

/* Not on a wall of the level: on a floor, a ceiling or a cube.  Going into or
 * out of such a rift is a turn in three dimensions, not one round the vertical. */
static inline bool rift_free(const Portal *p)
{
    return p->nz != 0 || p->cube != 0;
}

/* What a shot hit: the face, and where. */
typedef struct {
    int x, y, nx, ny, nz; /* cell and outward normal, as in Portal (x = -1: a plain floor or ceiling) */
    int ux, uy;           /* floor / ceiling: the way the shot flew, the top of a rift put there */
    float ix, iy, iz;     /* impact point */
    int cube;             /* 1 + the perspective cube it hit, as in Portal */
} ShotHit;

typedef struct {
    float x, y, z, vz;
    bool alive, held;
    bool remote;  /* co-op: the partner moves this cube, we only show it */
    uint16_t ver; /* co-op: grows with every grab; the newer claim wins   */
    int sx, sy, respawn;
    bool persp;   /* a perspective cube                                   */
    float size;   /* ... its half-width is CUBE_R * size (a crate: 1)     */
    float rot;    /* ... which way it is turned: it turns with its carrier */
    float look;   /* ... carried by you: half-width per unit of depth, which is how big it looks */
    bool sunk;    /* ... it sits in a gap in the floor and fills it: ground, not a cube, until it is picked up */
} Cube;

typedef struct { /* the other player of a co-op game */
    bool on, dead, at_exit;
    float x, y, z, yaw;
    float walk, stride; /* for its walking animation: distance phase, and how much it is striding (0..1) */
    int deaths, shots;
    float squeeze;      /* how far it has narrowed its window, 0..1 */
    bool sight;         /* it says it has the picture of an eye plate in view */
} Peer;

typedef struct { /* "look here": 0 = yours, 1 = your partner's */
    float x, y, z;
    int life;
} Ping;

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
    IN_PING = 1 << 14,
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
    FX_PING = 1 << 12,
    FX_BRIDGE = 1 << 13, /* the halves of the bridge met, or came apart again */
    FX_LIGHT = 1 << 14,  /* a perspective cube came to lie on a heavy button, and is too small for it */
    FX_NO_ROOM = 1 << 15, /* a perspective cube cannot be put down where it is: you stand in it */
    FX_PLUG = 1 << 16,   /* a perspective cube came to fill a gap in the floor */
    FX_FELL = 1 << 17,   /* a cube was lost down a gap (with FX_CUBE_LOST) */
};

#define PING_LIFE 240

typedef struct {
    Level lv;
    uint8_t t[LV_MAX_H][LV_MAX_W]; /* live tiles (coins disappear) */
    float px, py, pz;              /* player feet position */
    float vx, vy, vz;
    float yaw;                     /* 0 = east, +pi/2 = south */
    float pitch;                   /* look up (+) / down (-)   */
    bool ground;
    int beam;                      /* ticks an up pad still holds you over its middle */
    float walk;                    /* head-bob phase */
    Cube cube[MAX_CUBES];
    int ncube, held;
    Portal p[MAX_PORTALS];
    uint32_t tick, win_tick;
    int jump_buf, deaths, shots, coins, coins_total;
    int nbtn, btn_x[MAX_BUTTONS], btn_y[MAX_BUTTONS], btn_ch[MAX_BUTTONS];
    bool open[NCHAN];              /* doors of that colour are open */
    bool won;
    int dead, fx;
    float shot_x, shot_y, shot_z;  /* last impact point */
    int shot_life, shot_who;
    bool shot_ok;
    int coin_x, coin_y;            /* the coin picked up this tick (FX_COIN) */

    bool coop;                     /* two players: both have to be at the exit */
    int who;                       /* 0 = first player (start 'S'), 1 = second ('T') */
    bool at_exit;
    Peer peer;
    Ping ping[2];

    /* The squeezed window (co-op).  squeeze is written by the game loop: how
     * much narrower this player's terminal window is than it has been, 0..1.
     * It only acts through a clamp plate - see update_bridge in game.c. */
    float squeeze;
    float bridge;                  /* how far the halves of every bridge are out: 0 = apart, 1 = they meet */

    /* Eye plates: from the middle of one, the paint on the walls and the
     * ceiling in front of it lines up into the picture of a bridge - and
     * while a player keeps that picture in view, the bridges close (game.c). */
    int neye;
    Eye eye[MAX_EYES];
    bool sight;                    /* you stand on an eye plate and have its picture in view */

    bool light;                    /* a perspective cube lies on a heavy button it is too small for */
} Game;

void  game_init(Game *g, const Level *lv);
void  game_init_coop(Game *g, const Level *lv, int who);
void  game_tick(Game *g, const TickInput *in);
int   game_tile(const Game *g, int x, int y);
bool  game_solid(const Game *g, int x, int y);
bool  game_blocks_view(const Game *g, int t); /* wall, metal, exit or a closed door */
bool  game_linked(const Game *g, int k);      /* rift k and its other end are both open */
bool  game_any_link(const Game *g);
int   game_door_mask(const Game *g);
int   game_portal_face(const Game *g, int x, int y, int nx, int ny);
void  game_face_center(const Portal *p, float *cx, float *cy);
void  game_portal_xform(const Game *g, int from, float *x, float *y, float *dx, float *dy);
float game_portal_angle(const Game *g, int from);
/* A rift in space: middle of its face c, outward normal n, its top up, and
 * right = up x n.  Floor and ceiling rifts lie flat, wall rifts stand, and
 * one on a cube stands wherever the cube is, turned as the cube is turned. */
void  game_rift_frame(const Game *g, const Portal *p, float c[3], float n[3], float up[3], float right[3]);
/* into rift `from`, out of the other end, in three dimensions: a point (may
 * be NULL) and a direction (may be NULL) */
void  game_portal_xform3(const Game *g, int from, float p[3], float d[3]);
bool  game_button_down(const Game *g, int x, int y);
/* returns true if the face hit can take a rift */
bool  game_trace_shot(const Game *g, float ox, float oy, float oz, float yaw, float pitch, ShotHit *h);
void  game_held_pos(const Game *g, float *x, float *y);
/* half the width of a cube, and how far a point is from the square it stands on (0: under it) */
static inline float game_cube_r(const Cube *c)
{
    return c->persp ? CUBE_R * c->size : CUBE_R;
}
float game_cube_dist(const Cube *c, float x, float y);
/* a perspective cube over a gap: does it fill it? */
static inline bool game_cube_plugs(const Cube *c)
{
    return c->persp && game_cube_r(c) >= PLUG_MIN && game_cube_r(c) <= PLUG_MAX;
}
void  game_finish(Game *g, uint32_t ticks);   /* co-op: the partner reports the chamber cleared */
bool  game_take_coin(Game *g, int x, int y);  /* co-op: the partner picked this coin up */
int   game_on_clamp(const Game *g);           /* who stands on a clamp plate: 1 = you, 2 = your partner (bits) */
float game_clamp_squeeze(const Game *g, int x, int y); /* squeeze of whoever stands on that clamp plate, -1 = nobody */
/* a point of a bridge cell: >= 0 on a half, that far behind its tip; < 0 over
 * the gap.  *west_east (may be NULL): which way the span runs. */
float game_bridge_depth(const Game *g, float x, float y, bool *west_east);
bool  game_bridge_deck(const Game *g, float x, float y);  /* is there deck under this point of a bridge cell? */
int   game_eye_at(const Game *g, int x, int y);           /* the eye plate in that cell, or -1 */
int   game_on_eye(const Game *g);                         /* who stands on an eye plate: 1 = you, 2 = your partner (bits) */
bool  game_eye_held(const Game *g, int k);                /* somebody has the picture of eye plate k in view */
/* The paint of the eye plates.  A point (x,y,z) of a wall or a ceiling, (nx,ny)
 * the way the wall faces (0,0 for a ceiling): the plate whose picture has paint
 * there, or -1.  Paint only lies where the plate's eye can see it.  Where two
 * pictures cross, the one of plate `first` is on top (-1: the lower number). */
int   game_eye_paint(const Game *g, int first, float x, float y, float z, float nx, float ny);
/* the picture itself, as the eye sees it: u to the right of and w above the
 * line of sight, both per unit of depth */
bool  game_eye_figure(float u, float w);

#endif
