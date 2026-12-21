// Grainfall: a falling-sand particle simulation compiled to WebAssembly.
//
// Every cell of the grid is one 32-bit word:
//   bits  0..7   material
//   bits  8..15  shade (per-particle colour variation, set at birth)
//   bits 16..23  life  (fire, smoke, steam, embers count down)
//   bits 24..31  tag   (low byte of the frame a particle last moved in)
//
// The grid is split into 32x32 chunks. Only chunks that changed last frame
// (or touch a chunk that did) are simulated, so a settled scene costs almost
// nothing and the budget goes to the parts that move.
//
// Built with plain clang for wasm32: no libc, no allocator, no exceptions.

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;

extern "C" void* memcpy(void* d, const void* s, unsigned long n) {
  u8* a = (u8*)d; const u8* b = (const u8*)s;
  while (n--) *a++ = *b++;
  return d;
}
extern "C" void* memset(void* d, int c, unsigned long n) {
  u8* a = (u8*)d;
  while (n--) *a++ = (u8)c;
  return d;
}

namespace {

// ------------------------------------------------------------------ setup --
constexpr int MAXW = 1024, MAXH = 1024, MAXC = MAXW * MAXH;
constexpr int CS = 32, CSHIFT = 5;                       // chunk size
constexpr int MAXCW = MAXW / CS, MAXCH = MAXH / CS;
constexpr int GSHIFT = 2;                                // glow map: 1/4 resolution
constexpr int MAXGW = MAXW >> GSHIFT, MAXGH = MAXH >> GSHIFT;

enum : u8 {
  EMPTY, STONE, WOOD, PLANT,                // solids
  SAND, ASH, POWDER,                        // powders
  OIL, WATER, LAVA,                         // liquids, light to heavy
  FIRE, SMOKE, STEAM,                       // gases
  EMBER,                                    // burning wood
  GRAVEL,                                   // stone shattered by a blast
  ACID, ICE,
  SPARK,                                    // firework spark (lives in flight)
  NMAT
};

u32 g_cells[MAXC];
u32 g_pixels[MAXC];
u32 g_glowPix[MAXGW * MAXGH];
u32 g_glowA[MAXGW * MAXGH * 3];
u32 g_glowB[MAXGW * MAXGH * 3];
u8  g_active[2][MAXCW * MAXCH];
u8* g_cur = g_active[0];
u8* g_nxt = g_active[1];

int W = 0, H = 0, CW = 0, CH = 0, GW = 0, GH = 0;
u32 g_frame = 0, g_tag = 0;
u32 g_seed = 0x9e3779b9u;
u32 g_particles = 0, g_activeChunks = 0;

// Material tables.
u8  g_kind[NMAT];        // 0 empty, 1 solid, 2 powder, 3 liquid, 4 gas
u8  g_canSwap[NMAT][NMAT];
u8  g_flammable[NMAT];   // ignition chance per frame next to fire, /256
u32 g_pal[NMAT][16];     // RGBA by shade
u32 g_firePal[256];
u32 g_lavaPal[64];
u32 g_sparkPal[16];

// ---------------------------------------------------------------- helpers --
inline u32 rnd() {
  u32 x = g_seed;
  x ^= x << 13; x ^= x >> 17; x ^= x << 5;
  return g_seed = x;
}
inline bool chance(u32 p16) { return (rnd() & 0xFFFFu) < p16; }   // p16 out of 65536
inline int  imin(int a, int b) { return a < b ? a : b; }
inline int  imax(int a, int b) { return a > b ? a : b; }

inline u32 mat(u32 c)   { return c & 0xFFu; }
inline u32 shade(u32 c) { return (c >> 8) & 0xFFu; }
inline u32 life(u32 c)  { return (c >> 16) & 0xFFu; }
inline u32 make(u32 m, u32 s, u32 l) { return m | (s << 8) | (l << 16) | (g_tag << 24); }
inline u32 withLife(u32 c, u32 l) { return (c & 0x0000FFFFu) | (l << 16) | (g_tag << 24); }
inline u32 stamp(u32 c) { return (c & 0x00FFFFFFu) | (g_tag << 24); }

u32 birthLife(u32 m) {
  switch (m) {
    case FIRE:  return 18 + (rnd() % 40);
    case SMOKE: return 60 + (rnd() % 90);
    case STEAM: return 90 + (rnd() % 120);
    case EMBER: return 140 + (rnd() % 110);
    default:    return 0;
  }
}
inline u32 spawn(u32 m) { return make(m, rnd() & 0xFFu, birthLife(m)); }

inline void markChunk(int cx, int cy) {
  if (cx >= 0 && cy >= 0 && cx < CW && cy < CH) g_nxt[cy * CW + cx] = 1;
}

// Wake the chunk holding (x,y), and its neighbours when the cell sits on a
// chunk border, so particles resting against that border get a look too.
inline void wake(int x, int y) {
  int cx = x >> CSHIFT, cy = y >> CSHIFT;
  int lx = x & (CS - 1), ly = y & (CS - 1);
  int dx = lx == 0 ? -1 : (lx == CS - 1 ? 1 : 0);
  int dy = ly == 0 ? -1 : (ly == CS - 1 ? 1 : 0);
  g_nxt[cy * CW + cx] = 1;
  if (dx) markChunk(cx + dx, cy);
  if (dy) markChunk(cx, cy + dy);
  if (dx && dy) markChunk(cx + dx, cy + dy);
}

inline void put(int x, int y, u32 c) { g_cells[y * W + x] = c; wake(x, y); }

inline void swapCells(int x, int y, int nx, int ny) {
  int i = y * W + x, j = ny * W + nx;
  u32 a = g_cells[i], b = g_cells[j];
  g_cells[i] = stamp(b);
  g_cells[j] = stamp(a);
  wake(x, y);
  wake(nx, ny);
}

inline bool inside(int x, int y) { return (unsigned)x < (unsigned)W && (unsigned)y < (unsigned)H; }
inline u32 at(int x, int y) { return inside(x, y) ? g_cells[y * W + x] : (u32)STONE; }

inline u32 rgba(int r, int g, int b, int a = 255) {
  return (u32)(r & 255) | ((u32)(g & 255) << 8) | ((u32)(b & 255) << 16) | ((u32)(a & 255) << 24);
}
inline int clamp255(int v) { return v < 0 ? 0 : (v > 255 ? 255 : v); }

void buildTables() {
  for (int m = 0; m < NMAT; ++m) g_kind[m] = 0;
  g_kind[STONE] = g_kind[WOOD] = g_kind[PLANT] = g_kind[EMBER] = 1;
  g_kind[SAND] = g_kind[ASH] = g_kind[POWDER] = g_kind[GRAVEL] = 2;
  g_kind[OIL] = g_kind[WATER] = g_kind[LAVA] = g_kind[ACID] = 3;
  g_kind[ICE] = 1;
  g_kind[SPARK] = 4;
  u8 dens[NMAT] = {};
  dens[OIL] = 1; dens[ACID] = 2; dens[WATER] = 3; dens[LAVA] = 4;
  g_kind[FIRE] = g_kind[SMOKE] = g_kind[STEAM] = 4;

  // Who may move into whose place. Liquids are ordered by density: OIL < WATER < LAVA.
  for (int a = 0; a < NMAT; ++a)
    for (int b = 0; b < NMAT; ++b) {
      u8 ok = 0;
      if (b == EMPTY) ok = 1;
      else if (g_kind[a] == 2 || g_kind[a] == 3) {
        if (g_kind[b] == 4) ok = 1;                                  // fall through gas
        else if (g_kind[a] == 2 && g_kind[b] == 3) ok = 1;           // sink in liquid
        else if (g_kind[a] == 3 && g_kind[b] == 3 && dens[a] > dens[b]) ok = 1;  // heavier liquid sinks
      }
      g_canSwap[a][b] = ok;
    }

  for (int m = 0; m < NMAT; ++m) g_flammable[m] = 0;
  g_flammable[WOOD] = 12;
  g_flammable[PLANT] = 20;
  g_flammable[OIL] = 90;
  g_flammable[POWDER] = 255;

  struct Base { int r, g, b, spread, a; };
  Base base[NMAT] = {};
  base[STONE]  = {84, 88, 98, 14, 255};
  base[WOOD]   = {112, 70, 40, 16, 255};
  base[PLANT]  = {58, 168, 72, 30, 255};
  base[SAND]   = {226, 186, 118, 26, 255};
  base[ASH]    = {130, 126, 122, 16, 255};
  base[POWDER] = {70, 66, 72, 14, 255};
  base[OIL]    = {78, 52, 92, 10, 255};
  base[WATER]  = {40, 120, 220, 18, 235};
  base[LAVA]   = {255, 90, 20, 0, 255};
  base[SMOKE]  = {70, 70, 76, 10, 140};
  base[STEAM]  = {200, 210, 225, 10, 120};
  base[EMBER]  = {150, 60, 24, 20, 255};
  base[GRAVEL] = {112, 110, 118, 24, 255};
  base[ACID]   = {96, 236, 70, 22, 235};
  base[ICE]    = {176, 220, 244, 16, 255};
  for (int m = 0; m < NMAT; ++m)
    for (int s = 0; s < 16; ++s) {
      int d = (s - 8) * base[m].spread / 8;
      if (m == SAND) {   // sand gets a warm-to-pale ramp so strata read well
        int t = s * 16;
        g_pal[m][s] = rgba(clamp255(196 + t / 6), clamp255(146 + t / 4), clamp255(84 + t / 3));
        continue;
      }
      if (m == WATER) {
        g_pal[m][s] = rgba(clamp255(30 + d / 2), clamp255(110 + d), clamp255(210 + d), 225);
        continue;
      }
      g_pal[m][s] = rgba(clamp255(base[m].r + d), clamp255(base[m].g + d), clamp255(base[m].b + d), base[m].a);
    }

  // Fire: by remaining life. Young fire is near white, old fire deep red.
  for (int l = 0; l < 256; ++l) {
    int t = l > 60 ? 60 : l;                 // 0..60
    int r = 255, g, b;
    if (t > 40)      { g = 230 + (t - 40);   b = 120 + (t - 40) * 4; }
    else if (t > 20) { g = 120 + (t - 20) * 5; b = 30 + (t - 20) * 4; }
    else             { g = 20 + t * 5;        b = 10 + t;        r = 160 + t * 5; }
    g_firePal[l] = rgba(clamp255(r), clamp255(g), clamp255(b), 255);
  }
  for (int i = 0; i < 64; ++i) {
    int t = i < 32 ? i : 63 - i;             // triangle wave 0..31..0
    g_lavaPal[i] = rgba(clamp255(200 + t * 2), clamp255(34 + t * 4), clamp255(8 + t / 2), 255);
  }
  static const int SP[16][3] = {
    {255, 70, 70}, {255, 150, 40}, {255, 230, 70}, {140, 255, 90}, {60, 230, 200}, {80, 170, 255},
    {150, 110, 255}, {240, 90, 255}, {255, 110, 180}, {255, 255, 255}, {255, 200, 120}, {120, 255, 255},
    {255, 90, 140}, {190, 255, 120}, {120, 140, 255}, {255, 180, 60}};
  for (int i = 0; i < 16; ++i) g_sparkPal[i] = rgba(SP[i][0], SP[i][1], SP[i][2], 255);
}

// ------------------------------------------------------------- reactions --
// ---------------------------------------------------------------- fliers --
// Grains thrown by blasts, wind and impacts leave the grid and fly as free
// bodies with real velocity and gravity, then drop back in where they land.
struct Flier { float x, y, vx, vy; u32 c; };
constexpr int MAXF = 1 << 17;
Flier g_fl[MAXF];
int g_nf = 0;
constexpr float GRAV = 0.11f;
float g_hx = 0.f, g_hy = 0.f;   // black hole position
int g_hole = 0, g_holeR = 0;    // steps left while held, pull radius
u32 g_eaten = 0;
inline float frand() { return (float)(rnd() & 0xFFFF) / 65535.f; }
inline float fsqrt(float v) { return __builtin_sqrtf(v); }

void launch(int x, int y, float vx, float vy) {
  if (g_nf >= MAXF) return;
  const int i = y * W + x;
  u32 c = g_cells[i];
  u32 m = mat(c);
  c = (g_kind[m] == 2 || g_kind[m] == 3) ? (c & 0x0000FFFFu) : (c & 0x00FFFFFFu);
  g_cells[i] = 0;
  wake(x, y);
  float s2 = vx * vx + vy * vy;
  if (s2 > 196.f) { float k = 14.f / fsqrt(s2); vx *= k; vy *= k; }
  g_fl[g_nf++] = {(float)x + 0.5f, (float)y + 0.5f, vx, vy, c};
}

bool ignite(int x, int y, u32 m);
void addFlash(int x, int y, int r);

// Blast: a core of fire, and everything loose within twice the radius
// thrown outwards. Strong blasts also shatter stone into gravel.
void explode(int cx, int cy, int r, float force) {
  const int R = r * 2;
  if (r >= 8) addFlash(cx, cy, r * 3);
  for (int y = cy - R; y <= cy + R; ++y)
    for (int x = cx - R; x <= cx + R; ++x) {
      if (!inside(x, y)) continue;
      const int dx = x - cx, dy = y - cy, d2 = dx * dx + dy * dy;
      if (d2 > R * R) continue;
      const float d = fsqrt((float)d2);
      const int i = y * W + x;
      u32 c = g_cells[i], m = mat(c);
      if (d <= (float)r) {
        if (m == EMPTY) { if (chance(40000)) put(x, y, spawn(FIRE)); continue; }
        if (m == POWDER || m == SMOKE || m == ASH || m == PLANT || m == OIL || m == FIRE) { put(x, y, spawn(FIRE)); continue; }
        if (m == WATER && chance(26000)) { put(x, y, spawn(STEAM)); continue; }
        if (m == STONE) {
          if (force < 5.f || d > (float)r * 0.75f) continue;
          g_cells[i] = make(GRAVEL, shade(c), 0);
        } else if (m == WOOD) {
          g_cells[i] = make(EMBER, shade(c), birthLife(EMBER));
        }
      } else {
        if (m == EMPTY || m == STONE || g_kind[m] == 4) continue;
        if (m == WOOD || m == PLANT) {
          if (d > (float)r * 1.4f) continue;
          g_cells[i] = (m == WOOD) ? make(EMBER, shade(c), birthLife(EMBER)) : spawn(FIRE);
          continue;
        }
      }
      m = mat(g_cells[i]);
      if (!(g_kind[m] == 2 || g_kind[m] == 3 || m == EMBER)) continue;
      const float k = force * (1.f - d / (float)(R + 1)) * (0.55f + 0.9f * frand());
      const float ux = d > 0.f ? (float)dx / d : 0.f, uy = d > 0.f ? (float)dy / d : -1.f;
      launch(x, y, ux * k * 1.1f, (uy * 0.5f - 0.9f) * k);   // a fountain: everything goes up and out
    }
}

bool deposit(const Flier& f) {
  if (mat(f.c) == SPARK) return false;
  const int x = (int)f.x, y = (int)f.y;
  if (x < 0 || x >= W || y < 0 || y >= H) return false;
  for (int k = 0; k < 4 && y - k >= 0; ++k) {
    const int i = (y - k) * W + x;
    const u32 t = mat(g_cells[i]);
    if (t == EMPTY || g_kind[t] == 4) { g_cells[i] = stamp(f.c); wake(x, y - k); return true; }
  }
  return false;
}

void stepFliers() {
  for (int i = 0; i < g_nf;) {
    Flier& f = g_fl[i];
    const u32 m = mat(f.c);
    const bool gas = g_kind[m] == 4;
    if (m == SPARK) {
      const u32 l = life(f.c);
      if (l <= 1) { g_fl[i] = g_fl[--g_nf]; continue; }
      f.c = (f.c & 0xFF00FFFFu) | ((l - 1) << 16);
      f.vy += 0.035f; f.vx *= 0.975f; f.vy *= 0.975f;
    } else if (gas) {
      const u32 l = life(f.c);
      if (l <= 2) { g_fl[i] = g_fl[--g_nf]; continue; }
      f.c = (f.c & 0xFF00FFFFu) | ((l - 1) << 16);
      f.vy -= 0.03f; f.vx *= 0.93f; f.vy *= 0.93f;
    } else {
      f.vy += GRAV; f.vx *= 0.997f;
    }
    if (g_hole) {
      // Pulled towards the black hole; swallowed at its edge.
      const float dx = g_hx - f.x, dy = g_hy - f.y, d2 = dx * dx + dy * dy;
      if (d2 < 16.f) { g_fl[i] = g_fl[--g_nf]; ++g_eaten; continue; }
      const float d = fsqrt(d2);
      float a = 260.f / (d2 + 400.f);
      if (a > 1.2f) a = 1.2f;
      f.vx += dx / d * a; f.vy += dy / d * a - (m == SPARK || gas ? 0.f : GRAV * 0.6f);
      f.vx *= 0.985f; f.vy *= 0.985f;
    }
    const float ax = f.vx < 0 ? -f.vx : f.vx, ay = f.vy < 0 ? -f.vy : f.vy;
    const int n = (int)(ax > ay ? ax : ay) + 1;
    const float sx = f.vx / (float)n, sy = f.vy / (float)n;
    int state = 0;                              // 0 flying, 1 landed, 2 left the world
    for (int k = 0; k < n; ++k) {
      const float nx = f.x + sx, ny = f.y + sy;
      if (nx < 0.f || nx >= (float)W || ny >= (float)H) { state = 2; break; }
      if (ny < 0.f) { f.x = nx; f.y = ny; continue; }   // above the sky: keep flying
      const int ix = (int)nx, iy = (int)ny;
      const u32 t = mat(g_cells[iy * W + ix]);
      if (t != EMPTY && !(g_kind[t] == 4 && !gas)) {
        if ((m == FIRE || m == EMBER) && g_flammable[t]) ignite(ix, iy, t);
        state = 1;
        break;
      }
      f.x = nx; f.y = ny;
    }
    if (state) {
      Flier done = g_fl[i];
      g_fl[i] = g_fl[--g_nf];
      if (state == 1) deposit(done);
      continue;
    }
    ++i;
  }
}

// --------------------------------------------------------------- meteors --
// Short bright flashes of light from blasts, drawn into the glow map.
struct Flash { int x, y, r, life; };
Flash g_flash[32];
void addFlash(int x, int y, int r) {
  for (int k = 0; k < 32; ++k)
    if (g_flash[k].life <= 0) { g_flash[k] = {x, y, r, 14}; return; }
}

struct Meteor { float x, y, vx, vy; int r; int on; };
Meteor g_met[4];
u32 g_autoAt = 0;
int g_autoX = 0, g_autoY = 0;
const float DIRX[8] = {1.f, 0.7071f, 0.f, -0.7071f, -1.f, -0.7071f, 0.f, 0.7071f};
const float DIRY[8] = {0.f, 0.7071f, 1.f, 0.7071f, 0.f, -0.7071f, -1.f, -0.7071f};

void launchMeteor(int tx, int ty) {
  for (int k = 0; k < 4; ++k) {
    Meteor& m = g_met[k];
    if (m.on) continue;
    m.r = imax(4, imin(W, H) / 45);
    const float side = (rnd() & 1) ? 1.f : -1.f;
    m.x = (float)tx - side * (float)(ty + m.r * 4) * 0.35f;
    m.y = (float)(-m.r * 4);
    float dx = (float)tx - m.x, dy = (float)ty - m.y;
    const float len = fsqrt(dx * dx + dy * dy);
    const float speed = 5.f + (float)H / 160.f;
    m.vx = dx / len * speed; m.vy = dy / len * speed;
    m.on = 1;
    return;
  }
}

void impact(Meteor& m) {
  const int cx = (int)m.x, cy = (int)m.y;
  explode(cx, cy, m.r * 3, 7.5f);
  const int r = m.r;
  for (int y = cy - r; y <= cy + r; ++y)
    for (int x = cx - r; x <= cx + r; ++x)
      if (inside(x, y) && (x - cx) * (x - cx) + (y - cy) * (y - cy) <= r * r) {
        const u32 t = mat(g_cells[y * W + x]);
        if (t == EMPTY || t == FIRE) put(x, y, spawn(LAVA));
      }
  m.on = 0;
}

void stepMeteors() {
  for (int k = 0; k < 4; ++k) {
    Meteor& m = g_met[k];
    if (!m.on) continue;
    m.vy += 0.03f;
    const float sp = fsqrt(m.vx * m.vx + m.vy * m.vy);
    const int n = (int)sp + 1;
    for (int s = 0; s < n && m.on; ++s) {
      m.x += m.vx / (float)n; m.y += m.vy / (float)n;
      if (m.y > (float)(H + m.r) || m.x < (float)-m.r * 8 || m.x > (float)(W + m.r * 8)) { m.on = 0; break; }
      for (int a = 0; a < 8; ++a) {
        const int px = (int)(m.x + DIRX[a] * (float)m.r), py = (int)(m.y + DIRY[a] * (float)m.r);
        if (!inside(px, py)) continue;
        const u32 t = mat(g_cells[py * W + px]);
        if (t == WOOD || t == PLANT || t == EMBER) {   // burns straight through light stuff
          put(px, py, t == PLANT ? spawn(FIRE) : spawn(EMBER));
          continue;
        }
        if (t != EMPTY && g_kind[t] != 4) { impact(m); break; }
      }
    }
    if (!m.on) continue;
    // Burning trail behind the rock.
    for (int j = 0; j < 14; ++j) {
      const float back = 0.4f + frand() * 2.2f;
      const int px = (int)(m.x - m.vx * back + (frand() - 0.5f) * (float)m.r * 1.6f);
      const int py = (int)(m.y - m.vy * back + (frand() - 0.5f) * (float)m.r * 1.6f);
      if (inside(px, py) && mat(g_cells[py * W + px]) == EMPTY)
        put(px, py, j < 9 ? spawn(FIRE) : spawn(SMOKE));
    }
  }
}

// ------------------------------------------------------------- fireworks --
struct Rocket { float x, y, vy; int fuse; u32 hue; int on; };
Rocket g_rk[16];

inline void sparkAt(float x, float y, float vx, float vy, u32 hue, u32 life) {
  if (g_nf >= MAXF) return;
  g_fl[g_nf++] = {x, y, vx, vy, (u32)SPARK | ((hue & 15u) << 12) | ((rnd() & 15u) << 8) | (life << 16)};
}

void launchRocket(int tx, int ty) {
  for (int k = 0; k < 16; ++k) {
    Rocket& r = g_rk[k];
    if (r.on) continue;
    int y0 = imax(ty + 1, 0);
    while (y0 < H - 1 && mat(g_cells[y0 * W + tx]) == EMPTY) ++y0;
    const float rise = (float)(y0 - ty) + 40.f;
    r.x = (float)tx + 0.5f; r.y = (float)y0;
    r.vy = -fsqrt(2.f * 0.06f * rise);
    r.fuse = (int)(-r.vy / 0.06f);
    r.hue = rnd() & 15u;
    r.on = 1;
    return;
  }
}

void burst(Rocket& r) {
  const int n = 320 + (int)(rnd() % 220);
  const u32 hue2 = (r.hue + 3 + (rnd() % 6)) & 15u;
  const float power = 2.4f + frand() * 1.6f;
  for (int i = 0; i < n; ++i) {
    float ux, uy, l2;
    do { ux = frand() * 2.f - 1.f; uy = frand() * 2.f - 1.f; l2 = ux * ux + uy * uy; } while (l2 > 1.f || l2 < 0.01f);
    const float l = fsqrt(l2), sp = power * (0.75f + 0.25f * frand());
    sparkAt(r.x, r.y, ux / l * sp, uy / l * sp, (i & 1) ? r.hue : hue2, 60 + (rnd() % 50));
  }
  addFlash((int)r.x, (int)r.y, 60);
  r.on = 0;
}

void stepRockets() {
  for (int k = 0; k < 16; ++k) {
    Rocket& r = g_rk[k];
    if (!r.on) continue;
    r.y += r.vy; r.vy += 0.06f;
    for (int j = 0; j < 3; ++j)
      sparkAt(r.x + (frand() - 0.5f), r.y + frand() * 2.f, (frand() - 0.5f) * 0.6f, 0.4f + frand() * 0.6f, 10, 10 + (rnd() % 12));
    if (--r.fuse <= 0) burst(r);
  }
}

// -------------------------------------------------------------- lightning --
struct Bolt { int n, life; u16 px[2048], py[2048]; };
Bolt g_bolt;

inline void boltPoint(int x, int y) {
  if (g_bolt.n < 2048 && inside(x, y)) { g_bolt.px[g_bolt.n] = (u16)x; g_bolt.py[g_bolt.n] = (u16)y; ++g_bolt.n; }
}

void strike(int tx, int ty) {
  g_bolt.n = 0;
  int x = tx + (int)(rnd() % 61) - 30, y = 0, hitX = -1, hitY = -1;
  int branchAt = (int)(rnd() % (unsigned)imax(1, ty)) ;
  while (y < H) {
    const int remain = imax(1, ty - y);
    int drift = (tx - x) * 2 / remain;
    if (drift > 2) drift = 2; if (drift < -2) drift = -2;
    const int nx = imin(W - 1, imax(0, x + drift + (int)(rnd() % 5) - 2));
    for (int xx = imin(x, nx); xx <= imax(x, nx); ++xx) boltPoint(xx, y);
    x = nx; ++y;
    if (y == branchAt) {            // one side branch for looks
      int bx = x, by = y, dir = (rnd() & 1) ? 1 : -1;
      for (int s = 0; s < 60 && by < H; ++s) { bx += dir * (int)(rnd() % 3); by += 1; boltPoint(bx, by); }
    }
    if (y < H && y >= ty - 2 && mat(g_cells[y * W + x]) != EMPTY && g_kind[mat(g_cells[y * W + x])] != 4) { hitX = x; hitY = y; break; }
    if (y < H && y < ty - 2 && mat(g_cells[y * W + x]) != EMPTY && g_kind[mat(g_cells[y * W + x])] != 4 && mat(g_cells[y * W + x]) != WATER) { hitX = x; hitY = y; break; }
  }
  g_bolt.life = 9;
  addFlash(tx, imax(0, ty / 2), imax(W, H) / 3);
  if (hitX < 0) return;
  // Electricity runs through water and boils it; everything else gets a blast.
  const u32 hm = mat(g_cells[hitY * W + hitX]);
  if (hm == WATER) {
    const int R = 30;
    for (int y2 = hitY - R; y2 <= hitY + R; ++y2)
      for (int x2 = hitX - R; x2 <= hitX + R; ++x2)
        if (inside(x2, y2) && mat(g_cells[y2 * W + x2]) == WATER &&
            (x2 - hitX) * (x2 - hitX) + (y2 - hitY) * (y2 - hitY) <= R * R && chance(9000))
          put(x2, y2, spawn(STEAM));
  }
  explode(hitX, hitY, 6, 4.f);
}

// --------------------------------------------------------------- volcano --
int g_ventX = -1, g_ventW = 6;
u32 g_ventNext = 0, g_ventUntil = 0;

void stepVolcano() {
  if (g_ventX < 0) return;
  if (g_frame >= g_ventNext && g_frame > g_ventUntil) {
    g_ventUntil = g_frame + 70 + (rnd() % 50);
    g_ventNext = g_ventUntil + 360 + (rnd() % 300);
    addFlash(g_ventX, H / 2, H / 3);
  }
  if (g_frame > g_ventUntil) return;
  for (int k = 0; k < 14; ++k) {
    const int x = g_ventX + (int)(rnd() % (unsigned)(2 * g_ventW + 1)) - g_ventW;
    if ((unsigned)x >= (unsigned)W) continue;
    for (int y = 0; y < H; ++y) {
      const u32 t = mat(g_cells[y * W + x]);
      if (t == EMPTY || g_kind[t] == 4) continue;
      if (t == WATER || t == ICE) { put(x, y, spawn(STEAM)); continue; }   // water on top boils off
      if (t == LAVA) launch(x, y, (frand() - 0.5f) * 3.6f, -(5.5f + frand() * 4.f));
      break;
    }
  }
}

// Light a flammable neighbour. Returns true if it caught.
bool ignite(int x, int y, u32 m) {
  if (!chance((u32)g_flammable[m] << 8)) return false;
  if (m == POWDER) { explode(x, y, 5, 2.6f); return true; }
  if (m == WOOD) { put(x, y, spawn(EMBER)); return true; }
  u32 f = spawn(FIRE);
  if (m == OIL) f = withLife(f, 50 + (rnd() % 60));
  put(x, y, f);
  return true;
}

const int NX[4] = {0, 0, -1, 1};
const int NY[4] = {-1, 1, 0, 0};

// ----------------------------------------------------------------- update --
// Grains and drops keep their fall speed in the life byte: free fall
// accelerates up to 6 cells a step, and anything they land on stops them.
inline void fall(int x, int y, u32 c, u32 below) {
  u32 v = life(c);
  v = v < 10 ? v + 1 : 10;
  int ty = y + 1;
  if (below == EMPTY) {
    int dist = 1 + (int)(v >> 1) - (int)(rnd() & 1);   // jitter keeps falling grains from marching in rows
    for (int k = 2; k <= dist; ++k) {
      if (y + k >= H || mat(g_cells[(y + k) * W + x]) != EMPTY) break;
      ty = y + k;
    }
  } else {
    v = 0;                                     // sinking through liquid or gas is slow
  }
  g_cells[y * W + x] = withLife(c, v);
  swapCells(x, y, x, ty);
}
inline void settle(int x, int y, u32 c) {
  if (life(c)) g_cells[y * W + x] = (c & 0xFF00FFFFu);
}

void updatePowder(int x, int y, u32 c, u32 m) {
  if (m == ASH && !chance(40000)) return;           // ash drifts down slowly
  if (y + 1 < H) {
    u32 b = mat(g_cells[(y + 1) * W + x]);
    if (g_canSwap[m][b] && (g_kind[b] != 3 || chance(36000))) { fall(x, y, c, b); return; }
    int d = (rnd() & 1) ? 1 : -1;
    for (int k = 0; k < 2; ++k, d = -d) {
      int nx = x + d;
      if ((unsigned)nx >= (unsigned)W) continue;
      u32 bd = mat(g_cells[(y + 1) * W + nx]);
      if (g_canSwap[m][bd] && (g_kind[bd] != 3 || chance(30000))) { settle(x, y, c); swapCells(x, y, nx, y + 1); return; }
    }
  }
  settle(x, y, c);
}

void updateLiquid(int x, int y, u32 c, u32 m) {
  int spread = 5;
  if (m == OIL) spread = 3;
  if (m == ACID) {
    // Acid eats whatever it touches, stone slowly, and is used up doing it.
    for (int k = 0; k < 4; ++k) {
      int nx = x + NX[k], ny = y + NY[k];
      if (!inside(nx, ny)) continue;
      u32 n = mat(g_cells[ny * W + nx]);
      if (n == EMPTY || n == ACID || g_kind[n] == 4) continue;
      u32 p = (n == STONE || n == GRAVEL) ? 500u : (n == LAVA ? 0u : 4500u);
      if (p && chance(p)) {
        put(nx, ny, chance(18000) ? spawn(SMOKE) : 0u);
        if (chance(20000)) { put(x, y, chance(20000) ? spawn(SMOKE) : 0u); return; }
      }
      wake(x, y);
    }
  }
  if (m == LAVA) {
    // Lava cools into stone where it meets water, and lights what it touches.
    for (int k = 0; k < 4; ++k) {
      int nx = x + NX[k], ny = y + NY[k];
      if (!inside(nx, ny)) continue;
      u32 n = mat(g_cells[ny * W + nx]);
      if (n == WATER) {
        // Water boils off in puffs; now and then the lava skin hardens.
        if (chance(5000)) put(nx, ny, spawn(STEAM));
        if (chance(500)) { put(x, y, make(STONE, 160 + (rnd() & 63), 0)); return; }
        wake(x, y);
        continue;
      }
      if (g_flammable[n]) ignite(nx, ny, n);
    }
    if (y > 0 && mat(g_cells[(y - 1) * W + x]) == EMPTY && chance(120)) put(x, y - 1, spawn(FIRE));
    if (!chance(26000)) return;                     // thick and slow
    spread = 1;
  }

  if (y + 1 < H) {
    u32 b = mat(g_cells[(y + 1) * W + x]);
    if (g_canSwap[m][b]) { fall(x, y, c, b); return; }
    settle(x, y, c);
    int d = (rnd() & 1) ? 1 : -1;
    for (int k = 0; k < 2; ++k, d = -d) {
      int nx = x + d;
      if ((unsigned)nx >= (unsigned)W) continue;
      if (g_canSwap[m][mat(g_cells[(y + 1) * W + nx])]) { swapCells(x, y, nx, y + 1); return; }
    }
  }
  // Flow sideways through empty space or gas, as far as `spread` cells.
  int d = (rnd() & 1) ? 1 : -1;
  for (int k = 0; k < 2; ++k, d = -d) {
    int best = 0;
    for (int s = 1; s <= spread; ++s) {
      int nx = x + d * s;
      if ((unsigned)nx >= (unsigned)W) break;
      u32 n = mat(g_cells[y * W + nx]);
      if (n != EMPTY && g_kind[n] != 4) break;
      best = s;
      // Stop early if there is a hole below: the drop is more interesting.
      if (y + 1 < H && mat(g_cells[(y + 1) * W + nx]) == EMPTY) break;
    }
    if (best) { swapCells(x, y, x + d * best, y); return; }
  }
  (void)c;
}

void updateFire(int x, int y, u32 c) {
  u32 l = life(c);
  if (l <= 1) {
    put(x, y, chance(22000) ? spawn(SMOKE) : 0u);
    return;
  }
  for (int k = 0; k < 4; ++k) {
    int nx = x + NX[k], ny = y + NY[k];
    if (!inside(nx, ny)) continue;
    u32 n = mat(g_cells[ny * W + nx]);
    if (n == WATER) {
      put(x, y, spawn(STEAM));
      if (chance(20000)) put(nx, ny, spawn(STEAM));
      return;
    }
    if (g_flammable[n]) ignite(nx, ny, n);
  }
  c = withLife(c, l - 1 - (rnd() & 1));
  if (chance(46000)) {
    int dx = (int)(rnd() % 3) - 1;
    int nx = x + dx, ny = y - 1;
    if (inside(nx, ny) && mat(g_cells[ny * W + nx]) == EMPTY) {
      g_cells[y * W + x] = c;
      swapCells(x, y, nx, ny);
      return;
    }
  }
  put(x, y, c);
}

void updateGas(int x, int y, u32 c, u32 m) {
  u32 l = life(c);
  if (l <= 1 || y == 0) {
    // Steam that has cooled turns back into rain now and then.
    u32 next = 0;
    if (m == STEAM && chance(y == 0 ? 9000 : 16000)) next = spawn(WATER);
    put(x, y, next);
    return;
  }
  c = withLife(c, l - 1);
  int dx = (int)(rnd() % 3) - 1;
  int nx = x + dx, ny = y - 1;
  if (chance(50000) && inside(nx, ny) && mat(g_cells[ny * W + nx]) == EMPTY) {
    g_cells[y * W + x] = c;
    swapCells(x, y, nx, ny);
    return;
  }
  int sx = x + ((rnd() & 1) ? 1 : -1);
  if (inside(sx, y) && mat(g_cells[y * W + sx]) == EMPTY && chance(30000)) {
    g_cells[y * W + x] = c;
    swapCells(x, y, sx, y);
    return;
  }
  put(x, y, c);
}

void updateEmber(int x, int y, u32 c) {
  u32 l = life(c);
  if (l <= 1) {
    put(x, y, chance(30000) ? spawn(ASH) : (chance(30000) ? spawn(SMOKE) : 0u));
    return;
  }
  for (int k = 0; k < 4; ++k) {
    int nx = x + NX[k], ny = y + NY[k];
    if (!inside(nx, ny)) continue;
    u32 n = mat(g_cells[ny * W + nx]);
    if (n == WATER) {                       // doused
      put(x, y, make(WOOD, shade(c), 0));
      if (chance(30000)) put(nx, ny, spawn(STEAM));
      return;
    }
    if (n == EMPTY && (k == 0 || chance(9000)) && chance(14000)) put(nx, ny, spawn(FIRE));
    else if (g_flammable[n]) ignite(nx, ny, n);
  }
  if (chance(20000)) c = withLife(c, l - 1);
  g_cells[y * W + x] = c;
  wake(x, y);
}

void updatePlant(int x, int y) {
  // Plants creep into neighbouring water.
  for (int k = 0; k < 4; ++k) {
    int nx = x + NX[k], ny = y + NY[k];
    if (!inside(nx, ny)) continue;
    if (mat(g_cells[ny * W + nx]) == WATER) {
      wake(x, y);
      if (chance(k == 0 ? 260 : 60)) put(nx, ny, spawn(PLANT));
      return;
    }
  }
}

void updateIce(int x, int y) {
  for (int k = 0; k < 4; ++k) {
    int nx = x + NX[k], ny = y + NY[k];
    if (!inside(nx, ny)) continue;
    u32 n = mat(g_cells[ny * W + nx]);
    if (n == FIRE || n == LAVA || n == EMBER) {          // melts
      if (chance(5000)) { put(x, y, spawn(WATER)); return; }
      wake(x, y);
    } else if (n == WATER) {                             // spreads frost into still water
      wake(x, y);
      if (chance(160)) put(nx, ny, spawn(ICE));
    }
  }
}

inline void updateCell(int x, int y) {
  u32 c = g_cells[y * W + x];
  u32 m = mat(c);
  if (m <= STONE || m == WOOD) return;
  if ((c >> 24) == g_tag) return;          // already moved this frame
  switch (g_kind[m]) {
    case 2: updatePowder(x, y, c, m); break;
    case 3: updateLiquid(x, y, c, m); break;
    case 4:
      if (m == FIRE) updateFire(x, y, c);
      else if (m == SPARK) put(x, y, 0u);
      else updateGas(x, y, c, m);
      break;
    default:
      if (m == EMBER) updateEmber(x, y, c);
      else if (m == PLANT) updatePlant(x, y);
      else if (m == ICE) updateIce(x, y);
      break;
  }
}

// ------------------------------------------------------------------ scene --
struct Emitter { int x, y, w; u8 m; u16 rate; u32 until; };
Emitter g_emit[8];
int g_nemit = 0;

u32 hash(u32 x) {
  x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; x ^= x >> 16;
  return x;
}
// Smooth 1-D value noise in [0,1].
float noise1(float x, u32 seed) {
  int i = (int)x; if (x < 0 && (float)i != x) --i;
  float f = x - (float)i;
  float a = (float)(hash((u32)i * 7919u + seed) & 0xFFFF) / 65535.f;
  float b = (float)(hash((u32)(i + 1) * 7919u + seed) & 0xFFFF) / 65535.f;
  float s = f * f * (3.f - 2.f * f);
  return a + (b - a) * s;
}
float fbm(float x, u32 seed) {
  return noise1(x, seed) * 0.6f + noise1(x * 2.3f, seed + 17) * 0.28f + noise1(x * 5.1f, seed + 41) * 0.12f;
}

void fillCell(int x, int y, u32 m, u32 s) {
  if (inside(x, y)) g_cells[y * W + x] = make(m, s, birthLife(m));
}

void clearAll() {
  for (int i = 0; i < W * H; ++i) g_cells[i] = 0;
  g_nemit = 0;
  g_nf = 0;
  for (int k = 0; k < 4; ++k) g_met[k].on = 0;
  for (int k = 0; k < 32; ++k) g_flash[k].life = 0;
  for (int k = 0; k < 16; ++k) g_rk[k].on = 0;
  g_bolt.life = 0; g_hole = 0;
  g_ventX = -1;
  g_autoAt = 0;
}

int g_surf[MAXW];
int g_bowl[MAXW];

// Carve a parabolic bowl into the dunes between fractions x0..x1 of the
// width, line it with stone at least three cells thick in every direction,
// and fill it with liquid up to just under its lower rim.
void digBowl(float fx0, float fx1, float fbottom, u32 liquid, u32 seed) {
  const int x0 = imax(1, (int)(fx0 * W)), x1 = imin(W - 2, (int)(fx1 * W));
  const int bottom = (int)(fbottom * H);
  const float c = (x0 + x1) * 0.5f, hw = (x1 - x0) * 0.5f;
  int rim = H;
  for (int x = x0; x <= x1; ++x) {
    float u = ((float)x - c) / hw;
    int top = g_surf[x];
    g_bowl[x] = top + (int)((float)(bottom - top) * (1.f - u * u));
  }
  rim = imin(g_surf[x0], g_surf[x1]);
  auto interior = [&](int x, int y) { return x > x0 && x < x1 && y < g_bowl[x]; };
  for (int x = x0 + 1; x < x1; ++x)
    for (int y = 0; y < g_bowl[x]; ++y) fillCell(x, y, EMPTY, 0);
  const int T = 3;
  for (int x = x0 - T; x <= x1 + T; ++x)
    for (int y = imax(0, rim - 2 * T); y < imin(H, bottom + T + 1); ++y) {
      if (!inside(x, y) || interior(x, y) || mat(g_cells[y * W + x]) == EMPTY) continue;
      bool near = false;
      for (int dy = -T; dy <= T && !near; ++dy)
        for (int dx = -T; dx <= T; ++dx)
          if (interior(x + dx, y + dy)) { near = true; break; }
      if (near) fillCell(x, y, STONE, rnd() & 0xFF);
    }
  const int level = rim + 3;
  for (int x = x0 + 1; x < x1; ++x) {
    for (int y = level; y < g_bowl[x]; ++y) fillCell(x, y, liquid, rnd() & 0xFF);
    if (liquid == WATER && hash((u32)x * 31u + seed) % 9 == 0 && g_bowl[x] - 1 > level)
      fillCell(x, g_bowl[x] - 1, PLANT, rnd() & 0xFF);
  }
}

// The opening scene: sand dunes in layers, a lake on the left, a lava pool on
// the right, a wooden hut packed with powder that is already on fire, and
// three heavy blocks hanging in the sky that drop the moment the page loads.
void buildValley(u32 seed) {
  clearAll();
  const float fw = (float)W, fh = (float)H;
  const float lake0 = 0.04f, lake1 = 0.34f, lava0 = 0.72f, lava1 = 0.93f;

  for (int x = 0; x < W; ++x) {
    float fx = (float)x / fw;
    int bed = (int)(fh * (0.93f + 0.03f * noise1(fx * 9.f, seed + 3)));
    int surf = (int)(fh * (0.50f + 0.12f * fbm(fx * 3.2f, seed)));
    g_surf[x] = surf;
    for (int y = bed; y < H; ++y) fillCell(x, y, STONE, rnd() & 0xFF);
    for (int y = surf; y < bed; ++y) {
      // Strata: bands of sand that wobble along the dune.
      float band = (float)y / fh * 26.f + 3.f * fbm(fx * 4.f, seed + 9);
      u32 s = ((u32)band * 37u % 12u) * 16u + (rnd() & 15);
      fillCell(x, y, SAND, s);
    }
  }
  // A lake on the left, a lava pool on the right, each in a stone-lined bowl.
  digBowl(lake0, lake1, 0.88f, WATER, seed);
  digBowl(lava0, lava1, 0.85f, LAVA, seed);
  g_ventX = (int)((lava0 + lava1) * 0.5f * fw);
  g_ventW = imax(4, W / 150);
  g_ventNext = g_frame + 260;
  g_ventUntil = 0;

  // Wooden hut with a powder keg inside, sitting on a stone slab.
  int hx0 = (int)(fw * 0.44f), hx1 = (int)(fw * 0.58f);
  int ground = H;
  for (int x = hx0; x <= hx1; ++x) {
    for (int y = 0; y < H; ++y) {
      if (mat(g_cells[y * W + x]) != EMPTY) { ground = imin(ground, y); break; }
    }
  }
  int floorY = ground - 1;
  for (int x = hx0 - 2; x <= hx1 + 2; ++x)
    for (int y = floorY - 2; y <= floorY; ++y) fillCell(x, y, STONE, rnd() & 0xFF);
  for (int x = hx0 - 2; x <= hx1 + 2; ++x)
    for (int y = floorY + 1; y < H; ++y) {
      if (mat(at(x, y)) != EMPTY) break;
      fillCell(x, y, STONE, rnd() & 0xFF);
    }
  int wallH = imax(14, (int)(fh * 0.14f));
  int top = floorY - 2 - wallH;
  for (int y = top; y < floorY - 2; ++y) {
    for (int t = 0; t < 3; ++t) { fillCell(hx0 + t, y, WOOD, rnd() & 0xFF); fillCell(hx1 - t, y, WOOD, rnd() & 0xFF); }
  }
  int mid = (hx0 + hx1) / 2, half = (hx1 - hx0) / 2 + 4;
  for (int r = 0; r <= half; ++r) {
    int y = top - (half - r) * 2 / 3;
    for (int x = mid - r; x <= mid + r; ++x)
      if (r >= half - 3 || x <= mid - r + 2 || x >= mid + r - 2) fillCell(x, y, WOOD, rnd() & 0xFF);
  }
  g_autoAt = g_frame + 75;            // a meteor arrives just after the blocks land
  g_autoX = mid;                       // straight into the powder keg
  g_autoY = floorY - 4;
  for (int y = floorY - 2 - wallH / 3; y < floorY - 2; ++y)
    for (int x = hx0 + 6; x <= hx1 - 6; ++x) fillCell(x, y, POWDER, rnd() & 0xFF);
  // Oil barrel spilt beside the hut, and the spark that starts it all.
  for (int y = floorY - 8; y < floorY - 2; ++y)
    for (int x = hx1 + 1; x < hx1 + 1 + (int)(fw * 0.05f); ++x) fillCell(x, y, OIL, rnd() & 0xFF);
  for (int y = floorY - 12; y < floorY - 8; ++y)
    for (int x = hx1 + 1; x < hx1 + 6; ++x) fillCell(x, y, FIRE, rnd() & 0xFF);
  for (int y = floorY - 10; y < floorY - 2; ++y) fillCell(hx1, y, EMBER, rnd() & 0xFF);

  // Blocks in the sky.
  const float squash = fw / fh * 1.4f < 1.f ? fw / fh * 1.4f : 1.f;   // tall screens: shorter blocks
  auto block = [&](float x0, float y0, float x1, float y1, u32 m, bool striped) {
    y1 = y0 + (y1 - y0) * squash;
    for (int y = (int)(fh * y0); y < (int)(fh * y1); ++y)
      for (int x = (int)(fw * x0); x < (int)(fw * x1); ++x) {
        u32 s = striped ? (((u32)(y / 5) * 5u % 12u) * 16u + (rnd() & 15)) : (rnd() & 0xFF);
        fillCell(x, y, m, s);
      }
  };
  block(0.07f, 0.03f, 0.27f, 0.30f, SAND, true);     // falls into the lake
  block(0.74f, 0.04f, 0.90f, 0.24f, WATER, false);   // falls onto the lava
  block(0.33f, 0.06f, 0.41f, 0.30f, SAND, true);
  // A wooden ledge with plant on it, for something to burn later.
  for (int x = (int)(fw * 0.60f); x < (int)(fw * 0.68f); ++x)
    for (int y = (int)(fh * 0.22f); y < (int)(fh * 0.22f) + 3; ++y) fillCell(x, y, WOOD, rnd() & 0xFF);

  g_emit[g_nemit++] = {(int)(fw * 0.62f), 0, imax(3, W / 160), SAND, 30000, g_frame + 420};

  for (int i = 0; i < CW * CH; ++i) g_nxt[i] = 1;
}

void runEmitters() {
  for (int e = 0; e < g_nemit; ++e) {
    Emitter& em = g_emit[e];
    if (g_frame > em.until) continue;
    for (int x = em.x; x < em.x + em.w; ++x)
      if (inside(x, em.y) && mat(g_cells[em.y * W + x]) == EMPTY && chance(em.rate)) {
        u32 s = (em.m == SAND) ? (u32)(((g_frame / 20) % 12) * 16 + (rnd() & 15)) : (rnd() & 0xFF);
        put(x, em.y, make(em.m, s, rnd() % 7));
      }
  }
}

// ----------------------------------------------------------------- render --
u32 colorOf(u32 c, int x, int y, u32& gr, u32& gg, u32& gb) {
  const u32 m = mat(c);
  const u32 flick = g_frame;
  switch (m) {
    case FIRE: {
      const u32 col = g_firePal[life(c)];
      gr = col & 255; gg = (col >> 8) & 255; gb = (col >> 16) & 255;
      return col;
    }
    case LAVA: {
      const u32 k = (shade(c) >> 3) + (((u32)x + (u32)y * 2u + (flick >> 1)) & 31u);
      gr = 150; gg = 38; gb = 6;
      return g_lavaPal[k & 63u];
    }
    case EMBER: {
      const u32 heat = (shade(c) + flick * 3u + (rnd() & 31)) & 127u;
      gr = 200; gg = 70; gb = 10;
      return rgba(clamp255(160 + (int)heat), clamp255(40 + (int)heat / 2), 10);
    }
    case SMOKE: case STEAM: {
      const u32 base = g_pal[m][shade(c) >> 4];
      const u32 l = life(c);
      u32 a = base >> 24;
      if (l < 40) a = a * l / 40;
      return (base & 0x00FFFFFFu) | (a << 24);
    }
    case SPARK: {
      const u32 base = g_sparkPal[(shade(c) >> 4) & 15u];
      u32 l = life(c); if (l > 24) l = 24;
      const u32 r = (base & 255) * l / 24, g = ((base >> 8) & 255) * l / 24, b = ((base >> 16) & 255) * l / 24;
      gr = r; gg = g; gb = b;
      return rgba((int)r, (int)g, (int)b, 255);
    }
    default:
      return g_pal[m][shade(c) >> 4];
  }
}

void blurGlow() {
  // Two separable box blurs of radius 2 on the quarter-resolution glow map.
  for (int pass = 0; pass < 2; ++pass) {
    for (int y = 0; y < GH; ++y)
      for (int x = 0; x < GW; ++x)
        for (int ch = 0; ch < 3; ++ch) {
          u32 s = 0;
          for (int k = -2; k <= 2; ++k) {
            int xx = imin(GW - 1, imax(0, x + k));
            s += g_glowA[(y * GW + xx) * 3 + ch];
          }
          g_glowB[(y * GW + x) * 3 + ch] = s / 5;
        }
    for (int y = 0; y < GH; ++y)
      for (int x = 0; x < GW; ++x)
        for (int ch = 0; ch < 3; ++ch) {
          u32 s = 0;
          for (int k = -2; k <= 2; ++k) {
            int yy = imin(GH - 1, imax(0, y + k));
            s += g_glowB[(yy * GW + x) * 3 + ch];
          }
          g_glowA[(y * GW + x) * 3 + ch] = s / 5;
        }
  }
}

}  // namespace

// ---------------------------------------------------------------- exports --
extern "C" {

__attribute__((export_name("init"))) int init(int w, int h, u32 seed) {
  W = imin(MAXW, imax(32, w));
  H = imin(MAXH, imax(32, h));
  CW = (W + CS - 1) / CS;
  CH = (H + CS - 1) / CS;
  GW = (W + (1 << GSHIFT) - 1) >> GSHIFT;
  GH = (H + (1 << GSHIFT) - 1) >> GSHIFT;
  g_seed = seed ? seed : 0x9e3779b9u;
  buildTables();
  buildValley(seed);
  return W * 65536 + H;
}

__attribute__((export_name("reset"))) void reset(u32 seed) { g_seed = seed | 1u; buildValley(seed); }

__attribute__((export_name("clear"))) void clear() {
  clearAll();
  for (int i = 0; i < CW * CH; ++i) g_nxt[i] = 1;
}

__attribute__((export_name("step"))) void step() {
  ++g_frame;
  g_tag = g_frame & 0xFFu;
  runEmitters();
  u8* t = g_cur; g_cur = g_nxt; g_nxt = t;
  for (int i = 0; i < CW * CH; ++i) g_nxt[i] = 0;

  u32 count = 0;
  for (int i = 0; i < CW * CH; ++i) count += g_cur[i];
  g_activeChunks = count;

  for (int y = H - 1; y >= 0; --y) {
    const u8* row = g_cur + (y >> CSHIFT) * CW;
    bool ltr = ((u32)y ^ g_frame) & 1u;
    for (int k = 0; k < CW; ++k) {
      int cx = ltr ? k : CW - 1 - k;
      if (!row[cx]) continue;
      int x0 = cx * CS, x1 = imin(W, x0 + CS);
      if (ltr) for (int x = x0; x < x1; ++x) updateCell(x, y);
      else     for (int x = x1 - 1; x >= x0; --x) updateCell(x, y);
    }
  }
  if (g_autoAt && g_frame >= g_autoAt) { launchMeteor(g_autoX, g_autoY); g_autoAt = 0; }
  stepMeteors();
  stepRockets();
  stepVolcano();
  stepFliers();
  if (g_hole) --g_hole;
  if (g_bolt.life) --g_bolt.life;
}

// Draw a disc of material. Solids overwrite anything but stone; loose
// materials only fill empty space, sprinkled so they fall as grains.
__attribute__((export_name("paint"))) void paint(int cx, int cy, int r, int m) {
  if (m < 0 || m >= NMAT) return;
  for (int y = cy - r; y <= cy + r; ++y)
    for (int x = cx - r; x <= cx + r; ++x) {
      if (!inside(x, y)) continue;
      int dx = x - cx, dy = y - cy;
      if (dx * dx + dy * dy > r * r) continue;
      u32 cur = mat(g_cells[y * W + x]);
      if (m == EMPTY) { if (cur != EMPTY) put(x, y, 0); continue; }
      if (m == FIRE) {
        if (g_flammable[cur]) { if (cur == POWDER) explode(x, y, 5, 2.6f); else if (cur == WOOD) put(x, y, spawn(EMBER)); else put(x, y, spawn(FIRE)); }
        else if (cur == EMPTY && chance(30000)) put(x, y, spawn(FIRE));
        continue;
      }
      if (g_kind[m] == 1) {
        if (cur != (u32)m && (cur == EMPTY || g_kind[cur] >= 2)) put(x, y, spawn((u32)m));
        continue;
      }
      if (cur != EMPTY && g_kind[cur] != 4) continue;
      u32 density = (g_kind[m] == 3) ? 46000 : (g_kind[m] == 4 ? 30000 : 26000);
      if (chance(density)) put(x, y, spawn((u32)m));
    }
}

__attribute__((export_name("render"))) void render() {
  const int n = GW * GH * 3;
  for (int i = 0; i < n; ++i) g_glowA[i] = 0;
  u32 particles = 0;
  for (int y = 0; y < H; ++y) {
    u32* gl = g_glowA + (y >> GSHIFT) * GW * 3;
    for (int x = 0; x < W; ++x) {
      const int i = y * W + x;
      const u32 c = g_cells[i];
      const u32 m = mat(c);
      if (m == EMPTY) { g_pixels[i] = 0; continue; }
      particles += (m != STONE);
      u32 gr = 0, gg = 0, gb = 0;
      g_pixels[i] = colorOf(c, x, y, gr, gg, gb);
      if (gr | gg | gb) {
        u32* g = gl + (x >> GSHIFT) * 3;
        g[0] += gr; g[1] += gg; g[2] += gb;
      }
    }
  }
  // Flying grains, drawn with a short streak along their motion.
  for (int k = 0; k < g_nf; ++k) {
    const Flier& f = g_fl[k];
    if (f.y < 0.f) continue;
    u32 gr = 0, gg = 0, gb = 0;
    const u32 col = colorOf(f.c, (int)f.x, (int)f.y, gr, gg, gb) | 0xFF000000u;
    const bool spark = mat(f.c) == SPARK;
    if (spark) { gr *= 3; gg *= 3; gb *= 3; }
    const int trail = spark ? 4 : 2;
    for (int t = 0; t < trail; ++t) {
      const float back = spark ? 0.8f : 0.5f;
      const int x = (int)(f.x - f.vx * back * (float)t), y = (int)(f.y - f.vy * back * (float)t);
      if (!inside(x, y)) continue;
      g_pixels[y * W + x] = col;
      if (gr | gg | gb) {
        u32* g = g_glowA + ((y >> GSHIFT) * GW + (x >> GSHIFT)) * 3;
        g[0] += gr; g[1] += gg; g[2] += gb;
      }
    }
  }
  particles += (u32)g_nf;
  // Meteors: a white-hot rock with a strong light.
  for (int k = 0; k < 4; ++k) {
    const Meteor& m = g_met[k];
    if (!m.on) continue;
    const int cx = (int)m.x, cy = (int)m.y, r = m.r;
    for (int y = cy - r; y <= cy + r; ++y)
      for (int x = cx - r; x <= cx + r; ++x) {
        const int d2 = (x - cx) * (x - cx) + (y - cy) * (y - cy);
        if (!inside(x, y) || d2 > r * r) continue;
        const int t = 255 - d2 * 200 / (r * r + 1);
        g_pixels[y * W + x] = rgba(255, clamp255(120 + t / 2), clamp255(t / 3));
        u32* g = g_glowA + ((y >> GSHIFT) * GW + (x >> GSHIFT)) * 3;
        g[0] += 900; g[1] += 420; g[2] += 120;
      }
  }
  if (g_bolt.life) {
    const u32 hot = (u32)g_bolt.life * 28u;
    for (int k = 0; k < g_bolt.n; ++k) {
      const int x = g_bolt.px[k], y = g_bolt.py[k];
      g_pixels[y * W + x] = (g_bolt.life & 1) ? rgba(255, 255, 255) : rgba(200, 220, 255);
      u32* g = g_glowA + ((y >> GSHIFT) * GW + (x >> GSHIFT)) * 3;
      g[0] += hot; g[1] += hot; g[2] += hot * 3 / 2;
    }
  }
  if (g_hole) {
    const int hx = (int)g_hx, hy = (int)g_hy, r = 7;
    for (int y = hy - r; y <= hy + r; ++y)
      for (int x = hx - r; x <= hx + r; ++x)
        if (inside(x, y) && (x - hx) * (x - hx) + (y - hy) * (y - hy) <= r * r) g_pixels[y * W + x] = rgba(0, 0, 0);
    const int gx = hx >> GSHIFT, gy = hy >> GSHIFT;
    const u32 pulse = 400u + ((g_frame * 9u) & 255u);
    for (int y = gy - 8; y <= gy + 8; ++y)
      for (int x = gx - 8; x <= gx + 8; ++x) {
        if (x < 0 || y < 0 || x >= GW || y >= GH) continue;
        const int d2 = (x - gx) * (x - gx) + (y - gy) * (y - gy);
        if (d2 < 3 || d2 > 64) continue;
        u32* g = g_glowA + (y * GW + x) * 3;
        g[0] += pulse * 2 / 3; g[1] += pulse / 4; g[2] += pulse * 3 / 2;
      }
  }
  for (int k = 0; k < 32; ++k) {
    Flash& f = g_flash[k];
    if (f.life <= 0) continue;
    const int gx = f.x >> GSHIFT, gy = f.y >> GSHIFT, gr = (f.r >> GSHIFT) + 1;
    const u32 s = (u32)f.life * 60u;
    for (int y = gy - gr; y <= gy + gr; ++y)
      for (int x = gx - gr; x <= gx + gr; ++x) {
        if (x < 0 || y < 0 || x >= GW || y >= GH) continue;
        const int d2 = (x - gx) * (x - gx) + (y - gy) * (y - gy);
        if (d2 > gr * gr) continue;
        const u32 w = s * (u32)(gr * gr - d2) / (u32)(gr * gr);
        u32* g = g_glowA + (y * GW + x) * 3;
        g[0] += w; g[1] += w * 3 / 4; g[2] += w / 3;
      }
    --f.life;
  }
  g_particles = particles;
  blurGlow();
  // Each glow cell sums 16 grid cells; scale so a fully burning block saturates.
  for (int i = 0; i < GW * GH; ++i) {
    u32 r = g_glowA[i * 3] >> 3, g = g_glowA[i * 3 + 1] >> 3, b = g_glowA[i * 3 + 2] >> 3;
    g_glowPix[i] = rgba((int)(r > 255 ? 255 : r), (int)(g > 255 ? 255 : g), (int)(b > 255 ? 255 : b), 255);
  }
}

__attribute__((export_name("bomb"))) void bomb(int x, int y, int r) {
  if (inside(x, y)) explode(x, y, imax(4, r), 7.f);
}

// Throw loose material under the brush with the pointer's velocity.
__attribute__((export_name("fling"))) void fling(int cx, int cy, int r, float vx, float vy) {
  for (int y = cy - r; y <= cy + r; ++y)
    for (int x = cx - r; x <= cx + r; ++x) {
      if (!inside(x, y) || (x - cx) * (x - cx) + (y - cy) * (y - cy) > r * r) continue;
      const u32 m = mat(g_cells[y * W + x]);
      if (!(g_kind[m] == 2 || g_kind[m] == 3 || m == EMBER)) continue;
      if (!chance(24000)) continue;
      launch(x, y, vx * (0.7f + 0.6f * frand()), vy * (0.7f + 0.6f * frand()) - 0.6f);
    }
}

__attribute__((export_name("meteor"))) void meteor(int x, int y) { launchMeteor(x, imax(0, y)); }
__attribute__((export_name("firework"))) void firework(int x, int y) { if (inside(x, imax(0, y))) launchRocket(x, imax(0, y)); }
__attribute__((export_name("lightning"))) void lightning(int x, int y) { if (inside(x, y)) strike(x, y); }

// Hold a black hole at (x,y): loose material within r is torn out of the
// grid and spirals in. Call once per step while the pointer is held.
__attribute__((export_name("blackhole"))) void blackhole(int cx, int cy, int r) {
  if (!inside(cx, cy)) return;
  g_hx = (float)cx + 0.5f; g_hy = (float)cy + 0.5f; g_hole = 2; g_holeR = r;
  for (int y = cy - r; y <= cy + r; ++y)
    for (int x = cx - r; x <= cx + r; ++x) {
      if (!inside(x, y)) continue;
      const int dx = x - cx, dy = y - cy, d2 = dx * dx + dy * dy;
      if (d2 > r * r || d2 == 0) continue;
      const u32 m = mat(g_cells[y * W + x]);
      if (!(g_kind[m] == 2 || g_kind[m] == 3 || m == EMBER || m == FIRE || m == SMOKE || m == STEAM)) continue;
      const u32 p = (u32)(9000 * (r * r - d2) / (r * r)) + 300;
      if (!chance(p)) continue;
      const float d = fsqrt((float)d2);
      const float tx = -(float)dy / d, ty = (float)dx / d;      // swirl
      launch(x, y, tx * 2.2f - (float)dx / d * 0.6f, ty * 2.2f - (float)dy / d * 0.6f);
    }
}
__attribute__((export_name("eaten"))) u32 eaten() { return g_eaten; }
__attribute__((export_name("fliers"))) int fliers() { return g_nf; }

// Pour a material across the whole top edge for a number of steps.
__attribute__((export_name("storm"))) void storm(int m, int steps) {
  if (m <= 0 || m >= NMAT) return;
  if (g_nemit >= 8) g_nemit = 0;
  g_emit[g_nemit++] = {0, 0, W, (u8)m, 32000, g_frame + (u32)steps};
}

__attribute__((export_name("pixels"))) u32* pixels() { return g_pixels; }
__attribute__((export_name("glow"))) u32* glow() { return g_glowPix; }
__attribute__((export_name("glowWidth"))) int glowWidth() { return GW; }
__attribute__((export_name("glowHeight"))) int glowHeight() { return GH; }
__attribute__((export_name("particles"))) u32 particles() { return g_particles; }
__attribute__((export_name("activeChunks"))) u32 activeChunks() { return g_activeChunks; }
__attribute__((export_name("totalChunks"))) u32 totalChunks() { return (u32)(CW * CH); }
__attribute__((export_name("cellAt"))) u32 cellAt(int x, int y) { return mat(at(x, y)); }

}  // extern "C"
