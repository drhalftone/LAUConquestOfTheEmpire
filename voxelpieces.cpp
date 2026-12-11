#include "voxelpieces.h"

#include <QHash>
#include <QMap>
#include <QSet>
#include <QString>

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <random>

// A port of the "Legions of the Empire" pieces from LAUSinistarGame/characters.html.
// The sculpting helpers mirror the JavaScript ones (box, ball, rod, cone, gable, P,
// CUT, sym, limb, on, path) so the models below read line for line like the original.
// The one change: every place the original painted IMPERIAL red (and Caesar's purple)
// now paints TEAM, which the renderer tints with the owning player's color.

namespace {

constexpr double TAU = 6.283185307179586;

using V3 = std::array<double, 3>;

// ---------- Colors ----------

// A paint is a fixed sRGB color, or the owning player's color (team).
struct Paint {
    float r = 0.0f, g = 0.0f, b = 0.0f;
    bool team = false;

    Paint() = default;
    // "#rrggbb"
    Paint(const char *hex)
    {
        auto nibble = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return 0;
        };
        r = (nibble(hex[1]) * 16 + nibble(hex[2])) / 255.0f;
        g = (nibble(hex[3]) * 16 + nibble(hex[4])) / 255.0f;
        b = (nibble(hex[5]) * 16 + nibble(hex[6])) / 255.0f;
    }
};

Paint makeTeamPaint()
{
    Paint p;
    p.r = p.g = p.b = 1.0f;
    p.team = true;
    return p;
}

const Paint TEAM = makeTeamPaint();
const Paint SKIN("#e0b090");
const Paint STEEL("#b8bec9");
const Paint STEEL_D("#7e8594");
const Paint GOLD("#d8b040");
const Paint LEATHER("#6a4a2a");
const Paint WOOD("#7a5432");
const Paint WOOD_D("#4e3420");
const Paint TOGA("#ece6d6");
const Paint HORSE("#6a4428");
const Paint HORSE_D("#3a2414");
const Paint MARBLE("#e4dccb");
const Paint TILE_RED("#b5532e");
const Paint WALL_STONE("#9a9080");
const Paint WINDOW("#ffc860");
const Paint EYE("#2a1a10");
const QVector<Paint> PLASTER = {"#e8dcc0", "#ddd0b0", "#efe4cc"};
const QVector<Paint> FIRE = {"#ff8a2a", "#ffb040", "#ffd27a", "#ff5a1a"};

// ---------- Randomness ----------
// Seeded per model so the pieces look the same every run.

std::mt19937 &rng()
{
    static std::mt19937 generator(1);
    return generator;
}

double rnd(double a, double b)
{
    std::uniform_real_distribution<double> dist(a, b);
    return dist(rng());
}

Paint pick(const QVector<Paint> &choices)
{
    std::uniform_int_distribution<int> dist(0, choices.size() - 1);
    return choices[dist(rng())];
}

// JavaScript's Math.round (halves round up, also for negatives).
int jsRound(double v)
{
    return static_cast<int>(std::floor(v + 0.5));
}

// ---------- Shapes ----------

using InFn = std::function<bool(double, double, double)>;
using ColorFn = std::function<Paint(double, double, double)>;

struct Shape {
    V3 min;
    V3 max;
    InFn in;
};

struct Part {
    Shape s;
    ColorFn c;
    bool glow = false;
    bool cut = false;
    QString bone = QStringLiteral("body");
};

using Parts = QVector<Part>;

ColorFn picker(const QVector<Paint> &choices)
{
    return [choices](double, double, double) { return pick(choices); };
}

Shape box(double x0, double x1, double y0, double y1, double z0, double z1)
{
    return Shape{V3{x0, y0, z0}, V3{x1, y1, z1}, [](double, double, double) { return true; }};
}

Shape ball(double cx, double cy, double cz, double rx, double ry = -1.0, double rz = -1.0)
{
    if (ry < 0.0) ry = rx;
    if (rz < 0.0) rz = rx;
    return Shape{V3{cx - rx, cy - ry, cz - rz}, V3{cx + rx, cy + ry, cz + rz},
                 [=](double x, double y, double z) {
                     const double a = (x - cx) / rx, b = (y - cy) / ry, c = (z - cz) / rz;
                     return a * a + b * b + c * c <= 1.0;
                 }};
}

// A round-ended rod from a to b, its radius tapering from r0 to r1.
Shape rod(V3 a, V3 b, double r0, double r1 = -1.0)
{
    if (r1 < 0.0) r1 = r0;
    const double r = std::max(r0, r1);
    const V3 d{b[0] - a[0], b[1] - a[1], b[2] - a[2]};
    double dd = d[0] * d[0] + d[1] * d[1] + d[2] * d[2];
    if (dd == 0.0) dd = 1.0;
    Shape s;
    for (int i = 0; i < 3; ++i) {
        s.min[i] = std::min(a[i], b[i]) - r;
        s.max[i] = std::max(a[i], b[i]) + r;
    }
    s.in = [=](double x, double y, double z) {
        double t = ((x - a[0]) * d[0] + (y - a[1]) * d[1] + (z - a[2]) * d[2]) / dd;
        t = std::max(0.0, std::min(1.0, t));
        const double rr = r0 + (r1 - r0) * t;
        const double ex = x - a[0] - d[0] * t, ey = y - a[1] - d[1] * t, ez = z - a[2] - d[2] * t;
        return ex * ex + ey * ey + ez * ez <= rr * rr;
    };
    return s;
}

// An upright cone frustum round (cx, cy): radius r0 at z0 to r1 at z1.
Shape cone(double cx, double cy, double z0, double z1, double r0, double r1)
{
    const double r = std::max(r0, r1);
    const double span = (z1 - z0) != 0.0 ? (z1 - z0) : 1.0;
    return Shape{V3{cx - r, cy - r, z0}, V3{cx + r, cy + r, z1},
                 [=](double x, double y, double z) {
                     return std::hypot(x - cx, y - cy) <= r0 + (r1 - r0) * (z - z0) / span;
                 }};
}

// A pitched roof with its ridge running along x.
Shape gable(double x0, double x1, double y0, double y1, double z0, double pitch = 0.8)
{
    const double cy = (y0 + y1) / 2.0, hw = (y1 - y0) / 2.0;
    return Shape{V3{x0, y0, z0}, V3{x1, y1, z0 + hw * pitch + 0.5},
                 [=](double, double y, double z) { return z <= z0 + (hw - std::abs(y - cy)) * pitch; }};
}

Shape mirrorShape(const Shape &s)
{
    Shape m;
    m.min = V3{s.min[0], -s.max[1], s.min[2]};
    m.max = V3{s.max[0], -s.min[1], s.max[2]};
    const InFn in = s.in;
    m.in = [in](double x, double y, double z) { return in(x, -y, z); };
    return m;
}

// ---------- Parts ----------

// A part paints shape s with color c (a fixed paint, or a function of x, y, z).
Part P(const Shape &s, const Paint &c, bool glow = false)
{
    Part p;
    p.s = s;
    p.c = [c](double, double, double) { return c; };
    p.glow = glow;
    return p;
}

Part P(const Shape &s, ColorFn c, bool glow = false)
{
    Part p;
    p.s = s;
    p.c = std::move(c);
    p.glow = glow;
    return p;
}

// Carves the voxels of s away.
Part CUT(const Shape &s)
{
    Part p;
    p.s = s;
    p.cut = true;
    return p;
}

// A part and its mirror image across the figure's centre line.
Parts sym(const Part &p)
{
    Part m = p;
    m.s = mirrorShape(p.s);
    if (p.c) {
        const ColorFn c = p.c;
        m.c = [c](double x, double y, double z) { return c(x, -y, z); };
    }
    return Parts{p, m};
}

// A limb drawn on the figure's left (+y) and mirrored onto the right, as bones nameL and nameR.
Parts limb(const QString &name, const Part &p)
{
    Parts s = sym(p);
    s[0].bone = name + QLatin1Char('L');
    s[1].bone = name + QLatin1Char('R');
    return s;
}

Parts on(const QString &bone, Parts parts)
{
    for (Part &p : parts) p.bone = bone;
    return parts;
}

Parts on(const QString &bone, const Part &part)
{
    return on(bone, Parts{part});
}

// A chain of rods through pts, tapering from r0 to r1 along its length.
Parts path(const QVector<V3> &pts, double r0, double r1, const Paint &c, bool glow = false)
{
    Parts parts;
    const int n = pts.size();
    for (int i = 1; i < n; ++i) {
        const double ra = r0 + (r1 - r0) * (i - 1) / (n - 1);
        const double rb = r0 + (r1 - r0) * i / (n - 1);
        parts << P(rod(pts[i - 1], pts[i], ra, rb), c, glow);
    }
    return parts;
}

// Alternating bands, as on segmented plate.
ColorFn band(const Paint &a, const Paint &b)
{
    return [a, b](double, double, double z) { return jsRound(z) % 2 ? a : b; };
}

using Rig = QMap<QString, V3>;

// ---------- Sculpting ----------
// Samples the parts into voxels. Later parts repaint the voxels they cover, CUT parts
// carve voxels away, and lit voxels get a little random shading (grain) so surfaces
// read as texture rather than flat plastic.
VoxelModel sculpt(const Parts &parts, const Rig &rig = Rig(), double grain = 0.035)
{
    struct Cell {
        int x, y, z;
        float r, g, b;
        bool glow, team;
        QString bone;
    };
    QHash<quint64, Cell> cells;
    auto key = [](int x, int y, int z) -> quint64 {
        return (quint64(x + 1024) << 42) | (quint64(y + 1024) << 21) | quint64(z + 1024);
    };

    QStringList boneNames{QStringLiteral("body")};

    for (const Part &p : parts) {
        if (!p.cut && !boneNames.contains(p.bone)) boneNames << p.bone;
        for (int x = static_cast<int>(std::ceil(p.s.min[0])); x <= p.s.max[0]; ++x) {
            for (int y = static_cast<int>(std::ceil(p.s.min[1])); y <= p.s.max[1]; ++y) {
                for (int z = static_cast<int>(std::ceil(p.s.min[2])); z <= p.s.max[2]; ++z) {
                    if (!p.s.in(x, y, z)) continue;
                    if (p.cut) {
                        cells.remove(key(x, y, z));
                        continue;
                    }
                    const Paint c = p.c(x, y, z);
                    Cell cell{x, y, z, c.r, c.g, c.b, p.glow, c.team, p.bone};
                    if (!p.glow) {
                        if (c.team) {
                            const float k = 1.0f + static_cast<float>(rnd(-2.0 * grain, 2.0 * grain));
                            cell.r = cell.g = cell.b = k;
                        } else {
                            const float d = static_cast<float>(rnd(-grain, grain));
                            cell.r = std::clamp(c.r + d, 0.0f, 1.0f);
                            cell.g = std::clamp(c.g + d, 0.0f, 1.0f);
                            cell.b = std::clamp(c.b + d, 0.0f, 1.0f);
                        }
                    }
                    cells.insert(key(x, y, z), cell);
                }
            }
        }
    }

    VoxelModel model;
    if (cells.isEmpty()) return model;

    // Rest the lowest voxel on the floor.
    int z0 = cells.cbegin()->z;
    for (const Cell &c : cells) z0 = std::min(z0, c.z);

    model.boneNames = boneNames;
    for (const QString &name : boneNames) {
        if (rig.contains(name)) {
            const V3 p = rig.value(name);
            model.pivots << QVector3D(float(p[0]), float(p[1]), float(p[2] - z0));
        } else {
            model.pivots << QVector3D(0.0f, 0.0f, 0.0f);
        }
    }

    model.voxels.reserve(cells.size());
    for (const Cell &c : cells) {
        Voxel v;
        v.x = c.x;
        v.y = c.y;
        v.z = c.z - z0;
        v.r = c.r;
        v.g = c.g;
        v.b = c.b;
        v.glow = c.glow;
        v.team = c.team;
        v.bone = boneNames.indexOf(c.bone);
        model.height = std::max(model.height, v.z);
        model.voxels << v;
    }
    return model;
}

// ---------- Soldiers ----------

const Rig LEGION_RIG = {
    {"legL", V3{-0.3, 2, 8}}, {"legR", V3{-0.3, -2, 8}},
    {"armL", V3{0, 5, 15.5}}, {"armR", V3{0, -5, 15.5}},
};

// Shared by the legionary and the centurion: legs, tunic, arms and head.
Parts soldierBase(const ColorFn &armor, const Paint &sleeve)
{
    Parts ps;
    ps << limb("leg", P(box(-1.5, 1.5, 1, 3, 0, 1), LEATHER));                                    // sandals
    ps << limb("leg", P(rod({-0.3, 2, 1}, {-0.3, 2, 8}, 1.3),
                        [](double, double, double z) { return z < 4 && jsRound(z) % 2 ? LEATHER : SKIN; })); // laced shins
    ps << P(cone(0, 0, 6.5, 11, 4, 3.4), [](double x, double y, double z) {                        // tunic, leather strips
        return z < 8.5 && jsRound(std::atan2(y, x) * 4) % 2 ? LEATHER : TEAM;
    });
    ps << P(ball(0, 0, 13.5, 3.4, 4.3, 4), armor);                                                 // body armor
    ps << limb("arm", P(rod({0, 5, 15.5}, {2, 5.5, 10.5}, 1.2), sleeve));
    ps << limb("arm", P(ball(2.3, 5.6, 10, 1), SKIN));
    ps << P(ball(0.3, 0, 20, 2.6, 2.6, 2.8), SKIN);
    ps << sym(P(box(2.6, 2.6, 1, 1, 20.5, 20.5), EYE));                                            // eyes
    ps << P(ball(-0.3, 0, 21.6, 3, 3, 2.4), STEEL);                                                // helmet
    ps << P(box(-3.5, -1.5, -2.8, 2.8, 19, 20), STEEL);                                            // neck guard
    ps << sym(P(box(1, 2, 2.4, 2.9, 18, 21), STEEL_D));                                            // cheek guards
    return ps;
}

VoxelModel legionary()
{
    Parts ps = soldierBase(band(STEEL, STEEL_D), TEAM);
    ps << sym(P(ball(-0.3, 4.4, 16, 2.2, 1.9, 1.7), band(STEEL, STEEL_D)));                      // shoulder plates
    ps << P(box(-0.5, 0.5, -0.5, 0.5, 24, 24.5), GOLD);                                            // crest knob
    ps << on("armL", Parts{
        P(box(2.6, 3.6, 3, 10, 4, 18), [](double, double y, double z) {                            // tall shield
            return (y < 3.6 || y > 9.4 || z < 4.6 || z > 17.4) ? GOLD : TEAM;
        }),
        P(ball(3.8, 6.5, 11, 1.2), GOLD),                                                          // shield boss
    });
    ps << on("armR", Parts{
        P(rod({2.4, -5.6, 10}, {7.5, -5.6, 10.5}, 0.5), Paint("#e0e4ec")),                         // short sword
        P(box(1.5, 2.5, -6.6, -4.6, 9.5, 10.5), GOLD),
    });
    return sculpt(ps, LEGION_RIG);
}

VoxelModel centurion()
{
    const QVector<Paint> mail = {"#8a9088", "#7a8078", "#9aa098"};
    Parts ps = soldierBase(picker(mail), TEAM);                                                    // mail shirt
    ps << limb("leg", P(rod({0.6, 2, 2}, {0.6, 2, 7}, 1), STEEL));                                 // greaves
    for (const V3 &m : {V3{3.2, 1.6, 15}, V3{3.2, -1.6, 15}, V3{3.6, 0, 12.5}})
        ps << P(ball(m[0], m[1], m[2], 0.7), GOLD, true);                                          // medals
    ps << P(ball(-0.2, 0, 24.6, 0.9, 4, 2.4), TEAM);                                               // crest worn side to side
    ps << P(ball(-3.2, 0, 13.5, 1.3, 5.2, 7.5), TEAM);                                             // cloak
    ps << on("armR", P(rod({2.3, -5.6, 7}, {3, -5.6, 17}, 0.5), Paint("#5a3a1a")));                // vine staff
    return sculpt(ps, LEGION_RIG);
}

VoxelModel caesar()
{
    Parts ps;
    ps << limb("leg", P(box(-1.5, 1.5, 1, 3, 0, 1), LEATHER));
    ps << P(cone(0, 0, 0.5, 14, 4.6, 3.4), [](double x, double y, double z) {                      // toga, team border
        return x > 0 && std::abs(y - (z - 7) * 0.45) < 0.9 ? TEAM : TOGA;
    });
    ps << P(ball(0, 0, 15, 3.2, 4.2, 3.4), TOGA);
    ps << P(rod({2.4, 3.2, 17}, {2.8, -3, 8}, 1.1), TEAM);                                         // sash over the shoulder
    ps << P(ball(-2.8, 0, 13, 1.4, 5, 7.5), TEAM);                                                 // cloak
    ps << limb("arm", P(rod({0, 4.2, 16}, {2.2, 4.8, 11}, 1.3, 1.6), TOGA));
    ps << limb("arm", P(ball(2.6, 5, 10.5, 1), SKIN));
    ps << P(ball(0.2, 0, 20, 2.6, 2.6, 2.9), SKIN);
    ps << P(ball(-0.6, 0, 21.4, 2.8, 2.8, 2), Paint("#4a3020"));                                   // short hair
    ps << sym(P(box(2.6, 2.6, 1, 1, 20.5, 20.5), EYE));
    // A laurel wreath, open at the brow, its leaves alternating green and gold.
    for (int i = 0; i < 11; ++i) {
        const double a = 0.7 + i / 10.0 * (TAU - 1.4);
        ps << P(ball(std::cos(a) * 2.9, std::sin(a) * 2.9, 22, 0.75), i % 2 ? GOLD : Paint("#7ab040"), i % 2 == 1);
    }
    ps << on("armR", P(rod({2.6, -5, 9.5}, {2.6, -5, 13}, 0.8), Paint("#f0e8c8")));                // a scroll of decrees
    ps << on("armL", Parts{P(rod({2.6, 5, 3}, {2.6, 5, 19}, 0.45), GOLD),
                           P(ball(2.6, 5, 20, 1.1), GOLD, true)});                                 // eagle scepter
    return sculpt(ps, LEGION_RIG);
}

// The horseman: a horse that walks on diagonal pairs, its rider astride with spear and shield.
Parts legOf(double x, double y)
{
    return Parts{P(rod({x, y, 11}, {x + 0.5, y, 1}, 1.1), HORSE),
                 P(box(x - 1, x + 1.5, y - 1, y + 1, 0, 1), Paint("#1a1410"))};
}

VoxelModel eques()
{
    Parts ps;
    ps << on("legFL", legOf(6, 2)) << on("legFR", legOf(6, -2))
       << on("legBL", legOf(-6, 2)) << on("legBR", legOf(-6, -2));
    ps << P(ball(0, 0, 13.5, 9, 3.6, 3.8), HORSE);                                                 // body
    ps << P(rod({7, 0, 15}, {10, 0, 21}, 2.4, 1.7), HORSE);                                        // neck
    ps << P(rod({10, 0, 21.5}, {13.5, 0, 20}, 1.8, 1.3), HORSE);                                   // head
    ps << P(rod({6.3, 0, 17.5}, {9.4, 0, 23.5}, 1), HORSE_D);                                      // mane
    ps << sym(P(rod({10, 1, 23}, {9.6, 1.2, 25}, 0.5), HORSE));                                    // ears
    ps << sym(P(box(11.8, 11.8, 1, 1, 21.5, 21.5), Paint("#140c08")));                             // eyes
    ps << P(rod({-9, 0, 15}, {-12, 0, 8}, 1.2, 0.6), HORSE_D);                                     // tail
    ps << P(ball(0, 0, 17, 4, 3.9, 1), TEAM);                                                      // saddle cloth
    ps << sym(P(rod({1, 3.6, 17}, {2.5, 3.8, 12.5}, 1.1), TEAM));                                  // rider's legs
    ps << sym(P(box(2, 3.5, 3.2, 4.2, 11.5, 12.5), LEATHER));
    ps << P(ball(0, 0, 21.5, 2.6, 3.4, 3.4), band(STEEL, STEEL_D));                                // rider
    ps << P(ball(0.3, 0, 26.5, 2.2, 2.2, 2.4), SKIN);
    ps << P(ball(-0.2, 0, 27.8, 2.5, 2.5, 2), STEEL);
    ps << P(rod({-2, 0, 29.5}, {2, 0, 30.3}, 0.8), TEAM);                                          // plume
    ps << P(rod({2, -3, 22}, {2.5, -4.2, 17}, 0.9), TEAM);                                         // spear arm
    ps << P(rod({1, -4.2, 14}, {9, -4.2, 31}, 0.4), LEATHER);                                      // spear
    ps << P(rod({9, -4.2, 31}, {10, -4.2, 33.2}, 0.5, 0.1), Paint("#e0e4ec"));
    ps << P(ball(1, 4.4, 21, 2.4, 0.6, 3.4), [](double x, double, double z) {                      // oval shield
        return std::hypot(x - 1, (z - 21) * 0.7) > 1.9 ? GOLD : TEAM;
    });
    const Rig rig = {
        {"legFL", V3{6, 2, 11}}, {"legFR", V3{6, -2, 11}},
        {"legBL", V3{-6, 2, 11}}, {"legBR", V3{-6, -2, 11}},
    };
    return sculpt(ps, rig);
}

// A banner on a pole, as its own bone (flag0, flag1...) so it can flutter.
Parts banner(int k, double x, double y, double z, const Paint &color)
{
    return on(QStringLiteral("flag%1").arg(k), Parts{
        P(rod({x, y, z}, {x, y, z + 7}, 0.35), WOOD_D),
        P(box(x + 0.5, x + 4, y - 0.5, y + 0.5, z + 4, z + 6.5), color),
    });
}

// The siege engine: a wheeled frame whose throwing arm lies back on a twisted-rope skein.
Parts wheel(double x)
{
    return sym(P(ball(x, 6, 3, 3, 0.7, 3), [x](double px, double, double pz) {
        return std::hypot(px - x, pz - 3) > 2.2 || std::abs(px - x) < 0.5 || std::abs(pz - 3) < 0.5 ? WOOD_D : WOOD;
    }));
}

VoxelModel onager()
{
    Parts ps;
    ps << sym(P(box(-9, 9, 4, 5, 3, 5), WOOD));                                                    // side beams
    ps << P(box(-9, -8, -4, 4, 3, 5), WOOD) << P(box(6, 7, -4, 4, 3, 5), WOOD);                    // cross beams
    ps << sym(P(box(3, 4, 3.5, 4.5, 5, 15), WOOD));                                                // uprights
    ps << P(box(3, 4.5, -4.5, 4.5, 14, 15.5), WOOD_D);                                             // the bar that stops the arm
    ps << P(box(2, 3, -2.5, 2.5, 12.5, 14), Paint("#c8b080"));                                     // straw cushion
    ps << P(rod({0, -3.6, 5}, {0, 3.6, 5}, 1.4), TEAM);                                            // rope skein
    ps << on("wheelF", wheel(6)) << on("wheelB", wheel(-6));
    ps << on("throwArm", Parts{
        P(rod({0, 0, 5}, {-10, 0, 6.5}, 0.9), WOOD),
        P(ball(-10.5, 0, 7.6, 1.8, 1.8, 0.9), Paint("#3a2a1a")),                                   // sling cup
        P(ball(-10.5, 0, 8.8, 1.3), Paint("#8a8a90")),                                             // the stone
    });
    // Not in the original: a pennant on the left upright, so the owner reads at a glance.
    ps << banner(0, 3, 4, 15, TEAM);
    const Rig rig = {
        {"wheelF", V3{6, 0, 3}}, {"wheelB", V3{-6, 0, 3}}, {"throwArm", V3{0, 0, 5}},
        {"flag0", V3{3, 4, 15}},
    };
    return sculpt(ps, rig);
}

// The war galley: a bronze ram, a striped sail, shields along the rail and two banks of oars.
VoxelModel galley()
{
    Parts ps;
    ps << P(ball(0, 0, 4, 15, 4.4, 4), [](double, double, double z) {                              // hull
        return z > 5.5 ? Paint("#c8a050") : z > 4 ? TEAM : WOOD_D;
    });
    ps << CUT(box(-16, 16, -5, 5, 7, 12));
    ps << P(box(-12, 12, -3.4, 3.4, 6, 6.5), Paint("#8a6a4a"));                                    // deck
    ps << P(rod({13, 0, 3}, {18, 0, 2.5}, 1.1, 0.5), Paint("#c08a3a"));                            // ram
    ps << path({V3{-14, 0, 5}, V3{-16.5, 0, 8}, V3{-16, 0, 11}, V3{-14.5, 0, 12}}, 1, 0.6, WOOD_D); // curled stern
    ps << sym(P(box(11, 11, 2.6, 2.6, 4, 5), Paint("#f0f0f0")));                                   // painted eyes at the prow
    ps << P(rod({0, 0, 6}, {0, 0, 24}, 0.6), WOOD_D);                                              // mast
    ps << P(box(-0.4, 0.4, -7, 7, 11, 21), [](double, double y, double) {                          // sail
        return static_cast<int>(std::floor(y + 7)) % 4 < 2 ? TEAM : TOGA;
    });
    ps << P(rod({0, -7.5, 21}, {0, 7.5, 21}, 0.4), WOOD_D);                                        // yard
    const double shieldXs[] = {-9, -6, -3, 0, 3, 6, 9};
    for (int i = 0; i < 7; ++i)
        ps << sym(P(ball(shieldXs[i], 4.3, 6.5, 1, 0.5, 1), i % 2 ? GOLD : TEAM));                 // shields
    Parts oarsL, oarsR;
    for (double x : {-8.0, -4.0, 0.0, 4.0, 8.0}) {
        oarsL << P(rod({x, 4, 5.5}, {x - 1.5, 11, 0.5}, 0.6), WOOD);
        oarsR << P(rod({x, -4, 5.5}, {x - 1.5, -11, 0.5}, 0.6), WOOD);
    }
    ps << on("oarsL", oarsL) << on("oarsR", oarsR);
    const Rig rig = {{"oarsL", V3{0, 4, 5.5}}, {"oarsR", V3{0, -4, 5.5}}};
    return sculpt(ps, rig);
}

// ---------- Cities ----------
// Whitewashed houses under terracotta roofs round a marble temple, and the same
// behind a crenellated ring wall with corner towers and a gatehouse.

struct HouseSpec {
    double x, y, w, d, h;
};

// A house: walls, a lit window front and back, and a roof.
Parts house(const HouseSpec &s)
{
    Parts ps;
    ps << P(box(s.x - s.w / 2, s.x + s.w / 2, s.y - s.d / 2, s.y + s.d / 2, 1, s.h), pick(PLASTER));
    ps << P(box(s.x + s.w / 2, s.x + s.w / 2, s.y - 0.5, s.y + 0.5, s.h - 2, s.h - 1), WINDOW, true);
    ps << P(box(s.x - s.w / 2, s.x - s.w / 2, s.y - 0.5, s.y + 0.5, s.h - 2, s.h - 1), WINDOW, true);
    ps << P(gable(s.x - s.w / 2 - 0.5, s.x + s.w / 2 + 0.5, s.y - s.d / 2 - 0.6, s.y + s.d / 2 + 0.6, s.h + 1),
            picker({TILE_RED, "#a84a28", "#c25e36"}));
    return ps;
}

// The temple: a stepped platform, two rows of columns, a pediment and a gold statue.
Parts temple()
{
    Parts ps;
    ps << P(box(-4.5, 4.5, -3.5, 3.5, 1, 2), MARBLE) << P(box(-5, 5, -4, 4, 1, 1), Paint("#cfc6b2"));
    for (double x : {-3.5, -1.2, 1.2, 3.5})
        ps << sym(P(rod({x, 2.6, 2}, {x, 2.6, 7.5}, 0.6), MARBLE));
    ps << P(box(-4.5, 4.5, -3.3, 3.3, 8, 9), MARBLE);
    ps << P(gable(-4.8, 4.8, -3.6, 3.6, 9.5, 0.55), Paint("#d8d0c0"));
    ps << P(rod({0, 0, 2}, {0, 0, 5}, 0.8), GOLD, true) << P(ball(0, 0, 5.8, 0.9), GOLD, true);
    return ps;
}

// The ground a city stands on: a patch of grass with a ragged edge, not a disk. Its
// radius wanders round the base radius r in a few lumps (up to `lumps` voxels either
// way), and the rim is roughened voxel by voxel, so no two sides look alike.
double turfRadius(double r, double lumps, double x, double y)
{
    const double a = std::atan2(y, x);
    const double wave = 0.5 * std::sin(3 * a + 0.7) + 0.3 * std::sin(5 * a + 2.1) + 0.2 * std::sin(9 * a + 4.0);
    const double h = std::sin(jsRound(x) * 12.9898 + jsRound(y) * 78.233) * 43758.5453;
    const double grain = h - std::floor(h);   // 0..1, fixed for each voxel column
    return r + lumps * wave + (grain - 0.5) * 1.6;
}

Part turf(double r, double lumps)
{
    const double reach = r + lumps + 1;
    return P(Shape{V3{-reach, -reach, 0}, V3{reach, reach, 1},
                   [r, lumps](double x, double y, double) { return std::hypot(x, y) <= turfRadius(r, lumps, x, y); }},
             picker({"#5a6a3a", "#4e5e34", "#66753f"}));
}

const QVector<HouseSpec> CITY_HOUSES = {
    {-8, -5, 4, 3, 4}, {-8, 4, 3, 4, 5}, {7, -6, 4, 3, 4}, {8, 4, 3, 3, 5},
    {0, 9, 5, 3, 4}, {0, -9, 4, 3, 5}, {-4, 8, 3, 2, 3}, {5, 9, 2, 2, 3},
};

Parts cityParts()
{
    Parts ps;
    ps << turf(12.8, 1.3);
    ps << P(Shape{V3{-15, -15, 1}, V3{15, 15, 1}, [](double x, double y, double) {   // paved crossroads, out to the grass edge
                return (std::abs(x) <= 1 || std::abs(y) <= 1) && std::hypot(x, y) <= turfRadius(12.8, 1.3, x, y) - 1;
            }},
            Paint("#8a7a62"));
    ps << temple();
    for (const HouseSpec &h : CITY_HOUSES) ps << house(h);
    ps << banner(0, -3.5, -4.2, 9, TEAM);
    return ps;
}

const Rig CITY_RIG = {{"flag0", V3{-3.5, -4.2, 9}}};

VoxelModel city()
{
    return sculpt(cityParts(), CITY_RIG);
}

// Not in the original: the city in flames, for a city marked for destruction.
VoxelModel burningCity()
{
    Parts ps = cityParts();
    for (const HouseSpec &h : CITY_HOUSES)
        ps << P(cone(h.x, h.y, h.h + 1, h.h + 6, std::min(h.w, h.d) / 2 + 0.3, 0.3), picker(FIRE), true);
    ps << P(cone(0, 0, 9, 16, 3, 0.3), picker(FIRE), true);
    return sculpt(ps, CITY_RIG);
}

// Crenels: notches round the top of a ring wall or tower of radius r.
Parts crenels(double cx, double cy, double r, double z, int n)
{
    Parts ps;
    for (int i = 0; i < n; ++i) {
        const double a = (i + 0.5) / n * TAU;
        ps << CUT(ball(cx + std::cos(a) * r, cy + std::sin(a) * r, z, 0.9, 0.9, 1));
    }
    return ps;
}

VoxelModel walledCity()
{
    QVector<V3> towers;
    for (double a : {TAU / 8, 3 * TAU / 8, 5 * TAU / 8, 7 * TAU / 8})
        towers << V3{std::cos(a) * 11, std::sin(a) * 11, 0};

    Parts ps;
    ps << turf(14.5, 1.0);   // wide enough for the corner towers to stand on
    ps << temple();
    for (const HouseSpec &h : QVector<HouseSpec>{{-6, -3, 3, 3, 4}, {-5, 4, 3, 3, 5}, {5, -5, 3, 3, 4}, {5, 5, 3, 3, 4}})
        ps << house(h);
    ps << P(cone(0, 0, 1, 7, 11.8, 11.8), picker({WALL_STONE, "#8a8070", "#a49a8a"}));             // ring wall
    ps << CUT(cone(0, 0, 1, 8, 10.2, 10.2));
    ps << crenels(0, 0, 11, 7, 28);
    for (const V3 &t : towers) {
        ps << P(cone(t[0], t[1], 1, 10, 2.6, 2.4), picker({WALL_STONE, "#8a8070"}));
        ps << crenels(t[0], t[1], 2.4, 10, 6);
        ps << P(box(t[0] - 0.4, t[0] + 0.4, t[1] - 0.4, t[1] + 0.4, 7, 8), WINDOW, true);          // a lit arrow slit
    }
    // The gatehouse on the +x side: two squat towers and a dark archway between them.
    ps << sym(P(box(10, 13, 1.8, 4, 1, 9), picker({WALL_STONE, "#8a8070"})));
    ps << P(box(10.5, 12.5, -1.8, 1.8, 6, 9), WALL_STONE);
    ps << CUT(box(9, 14, -1.6, 1.6, 1, 5.5));
    ps << P(box(12.5, 12.5, -1.6, 1.6, 1, 5), Paint("#4e3420"));                                   // the gate itself
    Rig rig;
    for (int k = 0; k < towers.size(); ++k) {
        ps << banner(k, towers[k][0], towers[k][1], 10, k % 2 ? GOLD : TEAM);
        rig.insert(QStringLiteral("flag%1").arg(k), V3{towers[k][0], towers[k][1], 10});
    }
    return sculpt(ps, rig);
}

// ---------- Dialog icons ----------
// Not in the original: little scenes for the game's dialogs, in the style of the
// pixel-art icons they replace (front-on, chunky chibi soldiers with big heads), sculpted
// with the same tools and palette as the pieces. Drawn only as icons, from a low camera
// (see VoxelPieces::iconElevationDegrees).

const Paint SKIN_D("#c08a68");
const Paint HAIR("#d8b060");
const Paint BERRY("#c02828");
const Paint BLOOD("#8a1010");
const Paint IRON("#8a9098");
const Paint IRON_D("#5c626c");
const Paint BLADE("#e0e4ec");
const QVector<Paint> LEAVES = {"#3f9a30", "#5ab83a", "#2f7f28"};
const QVector<Paint> GRASS = {"#6ab83a", "#5aa834", "#7cc444"};
const QVector<Paint> CREAM = {"#ecdcb4", "#e2cfa0", "#f2e6c4", "#d8c494"};

// Moves parts by m (rotate, then translate) as if they had been sculpted there, so a
// figure can lean into a run or lie on the ground.
Parts transformed(const Parts &parts, const QMatrix4x4 &m)
{
    const QMatrix4x4 inv = m.inverted();
    auto toLocal = [inv](double x, double y, double z) {
        return inv.map(QVector3D(float(x), float(y), float(z)));
    };
    Parts out;
    for (const Part &p : parts) {
        Part q = p;
        V3 lo{1e9, 1e9, 1e9}, hi{-1e9, -1e9, -1e9};
        for (int c = 0; c < 8; ++c) {
            const QVector3D t = m.map(QVector3D(float(c & 1 ? p.s.max[0] : p.s.min[0]),
                                                float(c & 2 ? p.s.max[1] : p.s.min[1]),
                                                float(c & 4 ? p.s.max[2] : p.s.min[2])));
            for (int i = 0; i < 3; ++i) {
                lo[i] = std::min(lo[i], double(t[i]));
                hi[i] = std::max(hi[i], double(t[i]));
            }
        }
        q.s.min = lo;
        q.s.max = hi;
        const InFn in = p.s.in;
        q.s.in = [in, toLocal](double x, double y, double z) {
            const QVector3D l = toLocal(x, y, z);
            return in(l.x(), l.y(), l.z());
        };
        if (p.c) {
            const ColorFn c = p.c;
            q.c = [c, toLocal](double x, double y, double z) {
                const QVector3D l = toLocal(x, y, z);
                return c(l.x(), l.y(), l.z());
            };
        }
        out << q;
    }
    return out;
}

// A chibi legionary, as in the pixel art: big head, short body. Faces +x; hips at
// z 7, shoulders at z 13, head at z 18.5. The ankles (feet) and hands set the pose.
struct Stance {
    V3 footL, footR;
    V3 handL, handR;
};

enum class Armor { Steel, Gold };

Parts chibiLegionary(const Stance &s, Armor armor, const Paint &helmet, bool crest)
{
    Parts ps;
    auto leg = [&ps](const V3 &hip, const V3 &foot) {
        ps << P(box(foot[0] - 1.2, foot[0] + 2.2, foot[1] - 1.1, foot[1] + 1.1, foot[2] - 1, foot[2]), LEATHER);
        const double ankle = foot[2];
        ps << P(rod(foot, hip, 1.25), [ankle](double, double, double z) {                          // laced shins
            return z < ankle + 3 && jsRound(z) % 2 ? LEATHER : SKIN;
        });
    };
    leg(V3{0, 2.2, 7}, s.footL);
    leg(V3{0, -2.2, 7}, s.footR);
    // Team tunic, with a skirt of leather strips (pteruges) over it.
    ps << P(cone(0, 0, 5.5, 9.5, 3.9, 3.4), TEAM);
    ps << P(cone(0, 0, 6, 9, 4.2, 3.7), [](double x, double y, double) {
        return jsRound(std::atan2(y, x) * 5) % 2 ? LEATHER : Paint("#8a6238");
    });
    ps << CUT(cone(0, 0, 5.5, 7.5, 3.0, 3.0));
    if (armor == Armor::Steel) {                                                                  // lorica segmentata
        ps << P(ball(0, 0, 11.5, 3.2, 4.0, 3.6), band(STEEL, STEEL_D));
        ps << sym(P(ball(-0.2, 4.0, 13.4, 1.9, 1.7, 1.5), band(STEEL, STEEL_D)));
    } else {                                                                                      // gold muscle cuirass
        ps << P(ball(0, 0, 11.5, 3.2, 4.0, 3.6), GOLD);
        ps << sym(P(ball(2.9, 1.5, 12.2, 0.9, 1.3, 1.2), Paint("#ecc858")));
        ps << sym(P(ball(-0.2, 4.0, 13.4, 1.9, 1.7, 1.5), GOLD));
    }
    ps << P(box(-3.4, 3.4, -4.1, 4.1, 8.6, 9.4), Paint("#c89830"));                                // belt
    ps << P(rod({0, 4.6, 13.2}, s.handL, 1.1), SKIN) << P(ball(s.handL[0], s.handL[1], s.handL[2], 1.0), SKIN);
    ps << P(rod({0, -4.6, 13.2}, s.handR, 1.1), SKIN) << P(ball(s.handR[0], s.handR[1], s.handR[2], 1.0), SKIN);
    ps << sym(P(rod({0, 4.6, 13.2}, {0.4, 5.0, 11.8}, 1.25), TEAM));                               // sleeves
    ps << P(ball(0.3, 0, 18.5, 3.3, 3.2, 3.4), SKIN);                                              // the big head
    ps << sym(P(box(3, 3, 1, 1, 19, 19), EYE));
    ps << P(box(3, 3, 0, 0, 17, 17), SKIN_D);                                                      // mouth
    ps << P(ball(-0.3, 0, 20.4, 3.7, 3.6, 2.9), helmet);                                           // helmet bowl
    ps << P(box(2.6, 3.4, -3.4, 3.4, 20.4, 21.0), GOLD);                                           // brow band
    ps << sym(P(box(0.6, 2.2, 2.9, 3.5, 16.2, 19.6), helmet));                                     // cheek guards
    ps << P(box(-3.8, -2.0, -3.2, 3.2, 17, 18.4), helmet);                                         // neck guard
    if (crest) ps << P(ball(-0.6, 0, 24.4, 4.0, 1.1, 2.4), TEAM);                                  // crest, front to back
    return ps;
}

// Combat: a wide fighting stance, spear held high across the body, big shield on his left.
VoxelModel charge()
{
    Parts ps = chibiLegionary({{1.5, 5.5, 1}, {-1, -5.5, 1}, {3.6, 5.6, 11}, {4.6, -5.4, 20}},
                              Armor::Steel, STEEL, true);
    // A rounded scutum: team face, gold rim, steel boss.
    auto inShield = [](double, double y, double z) {
        return std::pow(std::abs(y - 6.5) / 5.0, 4) + std::pow(std::abs(z - 10.5) / 7.5, 4);
    };
    ps << P(Shape{V3{4.2, 1.5, 3}, V3{5.4, 11.5, 18}, [inShield](double x, double y, double z) {
                return inShield(x, y, z) <= 1.0;
            }},
            [inShield](double x, double y, double z) { return inShield(x, y, z) > 0.62 ? GOLD : TEAM; });
    ps << P(ball(5.6, 6.5, 10.5, 1.1, 1.7, 1.7), STEEL);
    ps << P(rod({5.4, 6, 1}, {4.4, -10, 28}, 0.65), WOOD);                                         // spear
    ps << P(rod({4.4, -10, 28}, {4.1, -12.5, 32}, 0.8, 0.3), BLADE);
    return sculpt(ps);
}

// Victory: gold armour and helmet, red cape, sword thrust up to the sky.
VoxelModel victory()
{
    Parts ps = chibiLegionary({{0.4, 2.6, 1}, {0.4, -2.6, 1}, {1.2, 5.6, 8}, {0.8, -5.8, 21.5}},
                              Armor::Gold, GOLD, true);
    ps << P(ball(-3.1, 0, 10.5, 1.0, 5.4, 8.5), TEAM);                                             // cape
    ps << CUT(box(-6, 0, -8, 8, -4, 1.5));
    ps << sym(P(rod({0.9, 2.2, 1.5}, {0.9, 2.3, 5}, 1.15), GOLD));                                  // greaves
    ps << P(rod({-0.6, -5.8, 22.5}, {2.2, -5.8, 22.5}, 0.55), GOLD);                                // cross-guard
    ps << P(rod({0.8, -5.8, 23}, {0.8, -5.8, 33}, 0.75, 0.35), Paint("#cfe4f4"));                   // blade
    ps << P(ball(0.8, -5.8, 20.3, 0.7), GOLD);                                                     // pommel
    return sculpt(ps);
}

// Defeat: fallen on his back on an oval of grass, sword dropped, blood beside him.
VoxelModel fallen()
{
    Parts body = chibiLegionary({{0, 3, 1}, {0.5, -3.2, 1}, {1.2, 8.5, 13}, {2.5, -7.5, 9}},
                                Armor::Steel, STEEL, true);
    QMatrix4x4 lay;   // tip him over backwards: front to the sky, head toward -x
    lay.translate(8, 0, 4.5);
    lay.rotate(-90, 0, 1, 0);

    Parts ps;
    ps << P(Shape{V3{-15, -12, 0}, V3{15, 12, 1}, [](double x, double y, double) {
                return (x / 15) * (x / 15) + (y / 12) * (y / 12) <= 1.0;
            }},
            picker(GRASS));
    ps << P(Shape{V3{-7, 5, 1}, V3{1, 11, 1}, [](double x, double y, double) {
                const double a = (x + 3) / 3.6, b = (y - 8) / 2.6, c = (x + 0.5) / 1.4, d = (y - 5.6) / 1.1;
                return a * a + b * b <= 1.0 || c * c + d * d <= 1.0;
            }},
            BLOOD);
    ps << transformed(body, lay);
    ps << P(rod({12.5, -1.8, 1.6}, {6.5, 6, 1.6}, 0.7), BLADE);                                    // dropped sword
    ps << P(rod({5, 4.6, 1.6}, {7.4, 6.8, 1.6}, 0.6), GOLD);
    return sculpt(ps);
}

// Retreat: running for his life, leaning into a long stride, arms pumping.
VoxelModel retreat()
{
    Parts runner = chibiLegionary({{5.5, 1.8, 2.5}, {-5, -1.6, 4.5}, {-3.5, 5.0, 10}, {4.2, -5.0, 12.5}},
                                  Armor::Steel, STEEL, true);
    QMatrix4x4 lean;
    lean.rotate(16, 0, 1, 0);   // top toward +x, the way he runs
    return sculpt(transformed(runner, lean));
}

// Capture: the upper body of a legionary behind bars, hands up gripping them.
VoxelModel captive()
{
    Parts ps = chibiLegionary({{0, 2.2, 1}, {0, -2.2, 1}, {4.0, 7, 23}, {4.0, -7, 23}},
                              Armor::Steel, STEEL, false);
    ps << CUT(box(-10, 10, -10, 10, -2, 6.5));                                                     // only the upper body shows
    for (double y : {-11.0, -7.0, -2.0, 2.0, 7.0, 11.0}) {
        ps << P(rod({5, y, 6.5}, {5, y, 30}, 0.7), [](double x, double, double) { return x >= 5 ? IRON : IRON_D; });
    }
    return sculpt(ps);
}

// Building walls: courses of cream ashlar rising unevenly behind scaffolding, a column
// at one end, a worker on the top deck and loose blocks at the foot.
VoxelModel wallWorks()
{
    Parts ps;
    auto ashlar = [](double, double y, double z) {
        const int iy = jsRound(y), iz = jsRound(z);
        const int row = iz / 2;
        if (iz % 2 == 0 || (iy + 13 + (row % 2) * 2) % 4 == 0) return Paint("#b8a88a");           // mortar joints
        return pick(CREAM);
    };
    ps << P(box(-3, 2, -12, 12, 0, 18), ashlar);
    ps << CUT(box(-4, 3, 4, 13, 15, 19)) << CUT(box(-4, 3, 8, 13, 12, 19));                         // unfinished top
    ps << P(box(-2, 1.5, 5, 8, 15, 16.5), pick(CREAM)) << P(box(-1, 2, 0, 3, 19, 20.5), pick(CREAM));
    ps << P(rod({0, -14, 0}, {0, -14, 20}, 1.9), Paint("#efe2c0"));                                // column
    ps << P(box(-2.4, 2.4, -16.4, -11.6, 20, 21.5), Paint("#e2d2aa"));                             // its capital
    for (double y : {-12.0, -2.0, 6.0, 13.0})
        ps << P(rod({5, y, 0}, {5, y, 21}, 0.55), WOOD);                                           // scaffold posts
    for (double z : {10.0, 18.0}) {
        ps << P(box(3.5, 6.5, -13, 14, z, z + 0.6), [](double, double y, double) {                  // plank decks
            return jsRound(y) % 5 == 0 ? WOOD_D : Paint("#9a6a3a");
        });
    }
    ps << P(rod({5.4, 6, 1}, {5.4, 13, 9.5}, 0.35), WOOD) << P(rod({5.4, 13, 1}, {5.4, 6, 9.5}, 0.35), WOOD);       // X braces
    ps << P(rod({5.4, 6, 11}, {5.4, 13, 17.5}, 0.35), WOOD) << P(rod({5.4, 13, 11}, {5.4, 6, 17.5}, 0.35), WOOD);
    // The worker: blue breeches, team tunic, red cap.
    ps << P(rod({5, -8.6, 19}, {5, -8.6, 22}, 0.6), Paint("#3050a0")) << P(rod({5, -7.4, 19}, {5, -7.4, 22}, 0.6), Paint("#3050a0"));
    ps << P(ball(5, -8, 23.8, 1.1, 1.5, 2), TEAM);
    ps << P(ball(5.2, -8, 26.6, 1.2), SKIN) << P(ball(5.0, -8, 27.6, 1.0, 1.0, 0.5), Paint("#c03020"));
    ps << P(rod({5, -6.8, 24.5}, {5.8, -5, 23}, 0.45), SKIN);
    ps << P(box(5, 9, -14, -10, 0, 2.5), pick(CREAM)) << P(box(6, 9, -9, -6, 0, 1.6), pick(CREAM)); // loose blocks
    return sculpt(ps);
}

// A player's flag: a cloth with a fold in it, flying from a pole on a small foot.
VoxelModel flag()
{
    Parts ps;
    ps << P(cone(0, 0, 0, 1.5, 2.2, 1.9), Paint("#8a6a5a"));
    ps << P(rod({0, 0, 1}, {0, 0, 26}, 0.6), Paint("#8a4a2a"));
    ps << P(ball(0, 0, 26.6, 1.1, 1.1, 0.7), Paint("#5a3020"));
    ps << P(Shape{V3{-1, 0.6, 13.5}, V3{2.5, 13, 24.5}, [](double x, double y, double z) {
                if (y < 0.6 || y > 13) return false;
                const double off = y < 6.5 ? 0.0 : 1.2, lift = y < 6.5 ? 0.0 : -0.8;   // the fold
                return std::abs(x - off) <= 0.6 && z >= 15 + lift && z <= 24 + lift;
            }},
            TEAM);
    return sculpt(ps);
}

// A player's banner on the income track along the bottom of the map: a Roman vexillum,
// a square cloth hung from a crossbar, with a gold fringe, on a round team-coloured base.
// Cloth and base are lit (unshaded) and edged with a pixel-white border so they stand
// out against the coins.
VoxelModel incomeMarker()
{
    const Paint white("#ffffff");
    const double cx = 1.6;   // the cloth hangs just in front of the pole
    Parts ps;
    ps << P(cone(0, 0, 0, 2, 7.6, 7.2), white, true);                                              // white rim
    ps << P(cone(0, 0, 0, 2.6, 6.2, 5.8), TEAM, true);                                             // base
    ps << P(rod({0, 0, 2}, {0, 0, 37}, 0.9), WOOD_D);                                              // pole
    ps << P(ball(0, 0, 38, 1.8), GOLD, true);                                                      // finial
    ps << P(rod({0, -9, 34}, {0, 9, 34}, 0.7), WOOD_D);                                            // crossbar
    ps << P(ball(0, -9.4, 34, 1.1), GOLD, true) << P(ball(0, 9.4, 34, 1.1), GOLD, true);           // its knobs
    ps << P(box(cx - 0.6, cx + 0.6, -8, 8, 15, 33), white, true);                                  // white border
    ps << P(box(cx - 0.9, cx + 0.9, -7, 7, 16, 32), TEAM, true);                                   // cloth
    ps << P(Shape{V3{cx - 0.6, -8, 12}, V3{cx + 0.6, 8, 15}, [](double, double y, double z) {      // fringe
                const int k = static_cast<int>(std::lround(y));
                if (k % 2 != 0) return false;
                return z >= (((k % 4) + 4) % 4 == 0 ? 12.5 : 13.5);   // tassels of two lengths
            }},
            GOLD, true);
    return sculpt(ps);
}

// The game's emblem: the emperor's bust, fair-haired and laurel-crowned, inside a wreath
// of two leafy branches rising from a knot of red berries, open at the top.
VoxelModel emblem()
{
    Parts ps;
    ps << P(ball(0, 0, 3.5, 4.0, 8.0, 5.5), TOGA) << CUT(box(-9, 9, -9, 9, -4, 0));                  // shoulders
    ps << P(ball(3.2, -5.2, 7, 1.2, 1.4, 1.4), GOLD, true);                                        // brooch
    ps << P(box(2, 4, -6.5, -4, 3, 6), TEAM);                                                      // a fold of cloak
    ps << P(rod({0, 0, 6}, {0.3, 0, 10}, 2.1), SKIN);                                              // neck
    ps << P(ball(-0.6, 0, 15.6, 4.7, 4.6, 4.2), HAIR);
    ps << P(ball(0.5, 0, 14, 4.4, 4.2, 4.8), [](double x, double y, double z) {                     // face, framed by hair
        return z > 16.5 || (std::abs(y) > 3 && z > 12) || (x < 1 && z > 11) ? HAIR : SKIN;
    });
    ps << sym(P(box(4, 4, 2, 2, 15, 15), EYE));
    ps << sym(P(box(4, 4, 1, 2, 16, 16), Paint("#a07040")));                                       // brows
    ps << P(box(5, 5, 0, 0, 13, 14), SKIN);                                                        // nose
    ps << P(box(4, 4, -1, 1, 12, 12), SKIN_D);                                                     // mouth
    for (int i = 0; i < 13; ++i) {                                                                 // gold laurel crown
        const double a = 0.55 + i / 12.0 * (TAU - 1.1);
        ps << P(ball(-0.5 + std::cos(a) * 4.5, std::sin(a) * 4.4, 17.4, 0.9), GOLD, i % 2 == 1);
    }

    Parts wreath;
    const double R = 11.5;
    for (int side : {1, -1}) {
        for (int i = 0; i < 16; ++i) {
            const double phi = 0.25 + i / 15.0 * 2.35;
            const double y = side * std::sin(phi) * R, z = -std::cos(phi) * R;
            const double ny = side * std::sin(phi), nz = -std::cos(phi);
            for (double off : {-1.5, 1.5}) {                                                       // a leaf either side of the stem
                const double o = off + (i % 2 ? 0.4 : -0.4);
                wreath << P(ball(0, y + ny * o, z + nz * o, 0.9, 1.3, 1.3), pick(LEAVES));
            }
            wreath << P(ball(0.3, y, z, 0.8), Paint("#2e6a22"));                                   // stem
            if (i % 4 == 2) wreath << P(ball(0.8, y - ny * 2.3, z - nz * 2.3, 0.6), BERRY, true);
        }
    }
    wreath << P(ball(0.5, 0, -R - 0.5, 1.2), BERRY, true) << sym(P(ball(0.5, 1.6, -R, 0.8), BERRY, true));
    QMatrix4x4 place;
    place.translate(-1, 0, 12.5);
    ps << transformed(wreath, place);
    return sculpt(ps);
}

} // namespace

VoxelModel VoxelPieces::build(VoxelPieceKind kind)
{
    rng().seed(1000u + static_cast<unsigned>(kind));
    switch (kind) {
        case VoxelPieceKind::Legionary:   return legionary();
        case VoxelPieceKind::Centurion:   return centurion();
        case VoxelPieceKind::Caesar:      return caesar();
        case VoxelPieceKind::Eques:       return eques();
        case VoxelPieceKind::Onager:      return onager();
        case VoxelPieceKind::Galley:      return galley();
        case VoxelPieceKind::City:        return city();
        case VoxelPieceKind::WalledCity:  return walledCity();
        case VoxelPieceKind::BurningCity: return burningCity();
        case VoxelPieceKind::Emblem:      return emblem();
        case VoxelPieceKind::Charge:      return charge();
        case VoxelPieceKind::Victory:     return victory();
        case VoxelPieceKind::Fallen:      return fallen();
        case VoxelPieceKind::Retreat:     return retreat();
        case VoxelPieceKind::Captive:     return captive();
        case VoxelPieceKind::WallWorks:   return wallWorks();
        case VoxelPieceKind::Flag:        return flag();
        case VoxelPieceKind::IncomeMarker: return incomeMarker();
        case VoxelPieceKind::Count:       break;
    }
    return VoxelModel();
}

const VoxelModel &VoxelPieces::model(VoxelPieceKind kind)
{
    static VoxelModel models[static_cast<int>(VoxelPieceKind::Count)];
    static bool built[static_cast<int>(VoxelPieceKind::Count)] = {};
    const int k = qBound(0, static_cast<int>(kind), static_cast<int>(VoxelPieceKind::Count) - 1);
    if (!built[k]) {
        models[k] = build(static_cast<VoxelPieceKind>(k));
        built[k] = true;
    }
    return models[k];
}

QVector<VoxelFace> VoxelPieces::exposedFaces(const VoxelModel &model)
{
    auto key = [](int x, int y, int z) -> quint64 {
        return (quint64(x + 1024) << 42) | (quint64(y + 1024) << 21) | quint64(z + 1024);
    };
    QSet<quint64> filled;
    filled.reserve(model.voxels.size());
    for (const Voxel &v : model.voxels) filled.insert(key(v.x, v.y, v.z));

    static const int dirs[5][2] = {{0, 1}, {0, -1}, {1, 1}, {1, -1}, {2, 1}};  // {axis, sign}
    QVector<VoxelFace> faces;
    for (int i = 0; i < model.voxels.size(); ++i) {
        const Voxel &v = model.voxels.at(i);
        for (const auto &d : dirs) {
            int n[3] = {v.x, v.y, v.z};
            n[d[0]] += d[1];
            if (!filled.contains(key(n[0], n[1], n[2]))) faces.append(VoxelFace{i, d[0], d[1]});
        }
    }
    return faces;
}

QVector<QMatrix4x4> VoxelPieces::restPose(const VoxelModel &model)
{
    QVector<QMatrix4x4> bones;
    for (int b = 0; b < model.boneNames.size(); ++b) {
        const QVector3D p = model.pivots.value(b);
        QMatrix4x4 m;
        m.translate(p.x(), p.y(), p.z() + 0.5f);
        const QString &name = model.boneNames.at(b);
        if (name.startsWith(QLatin1String("flag"))) {
            // As the original at time zero: sin(name length + banner number) * 0.35 rad.
            const float angle = static_cast<float>(std::sin(double(name.length() + name.mid(4).toInt())) * 0.35);
            m.rotate(angle * 57.29578f, 0.0f, 0.0f, 1.0f);
        }
        bones << m;
    }
    return bones;
}

float VoxelPieces::iconElevationDegrees(VoxelPieceKind kind)
{
    // The dialog scenes are seen nearly front-on, like the pixel art they replace; the
    // fallen soldier from higher, so he reads lying on the grass.
    switch (kind) {
        case VoxelPieceKind::Emblem:    return 6.0f;
        case VoxelPieceKind::Charge:    return 14.0f;
        case VoxelPieceKind::Victory:   return 14.0f;
        case VoxelPieceKind::Fallen:    return 38.0f;
        case VoxelPieceKind::Retreat:   return 12.0f;
        case VoxelPieceKind::Captive:   return 8.0f;
        case VoxelPieceKind::WallWorks: return 16.0f;
        case VoxelPieceKind::Flag:      return 12.0f;
        default:                        return ELEVATION_DEGREES;
    }
}

float VoxelPieces::yawDegrees(VoxelPieceKind kind)
{
    switch (kind) {
        case VoxelPieceKind::Legionary:
        case VoxelPieceKind::Centurion:
        case VoxelPieceKind::Caesar:      return 30.0f;
        case VoxelPieceKind::Eques:
        case VoxelPieceKind::Onager:      return 50.0f;
        case VoxelPieceKind::Galley:      return 65.0f;
        case VoxelPieceKind::City:
        case VoxelPieceKind::WalledCity:
        case VoxelPieceKind::BurningCity: return 20.0f;
        case VoxelPieceKind::Emblem:      return 0.0f;    // the bust looks straight out
        case VoxelPieceKind::Charge:      return 12.0f;
        case VoxelPieceKind::Victory:     return 18.0f;
        case VoxelPieceKind::Fallen:      return 297.0f;  // head to the upper right, feet to the left
        case VoxelPieceKind::Retreat:     return 290.0f;  // running off to the left
        case VoxelPieceKind::Captive:     return 0.0f;
        case VoxelPieceKind::WallWorks:   return 8.0f;
        case VoxelPieceKind::Flag:        return 22.0f;   // the cloth flies out to the right
        case VoxelPieceKind::IncomeMarker: return 22.0f;  // the banner flies out to the right
        case VoxelPieceKind::Count:       break;
    }
    return 30.0f;
}

QColor VoxelPieces::teamColor(QChar playerId)
{
    // Same hues as the player colors, toned down to read as dyed cloth.
    switch (playerId.toLatin1()) {
        case 'A': return QColor(0xb8, 0x2a, 0x2a);  // red
        case 'B': return QColor(0x2f, 0x8a, 0x3c);  // green
        case 'C': return QColor(0x2f, 0x58, 0xb8);  // blue
        case 'D': return QColor(0xd8, 0xb5, 0x2a);  // yellow
        case 'E': return QColor(0x45, 0x45, 0x4c);  // black (lifted so shading shows)
        case 'F': return QColor(0xd8, 0x70, 0x1e);  // orange
        default:  return QColor(0xa8, 0x24, 0x24);  // neutral: the original imperial red
    }
}

QColor VoxelPieces::vividTeamColor(QChar playerId)
{
    // Deep, fully saturated versions of teamColor's hues: they hold their own against
    // the copper and silver coins of the income track.
    switch (playerId.toLatin1()) {
        case 'A': return QColor(0xd0, 0x00, 0x00);  // red
        case 'B': return QColor(0x00, 0x9a, 0x1a);  // green
        case 'C': return QColor(0x00, 0x30, 0xe0);  // blue
        case 'D': return QColor(0xff, 0xc4, 0x00);  // yellow
        case 'E': return QColor(0x10, 0x10, 0x14);  // black
        case 'F': return QColor(0xff, 0x5a, 0x00);  // orange
        default:  return QColor(0xb0, 0x00, 0x00);  // neutral: imperial red
    }
}
