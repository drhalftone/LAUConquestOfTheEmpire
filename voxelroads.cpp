#include "voxelroads.h"

#include <QHash>
#include <QLineF>
#include <QPair>
#include <QQuaternion>
#include <QRect>
#include <QRectF>
#include <QtMath>

#include <algorithm>
#include <climits>
#include <cmath>
#include <functional>
#include <limits>
#include <queue>
#include <random>
#include <utility>
#include <vector>

namespace {

// ---------- Routing ----------

constexpr int GRID = 6;   // map pixels per routing cell

enum CellKind : uchar {
    Inside,      // one of the road's two territories
    Seam,        // ID 0: border lines and unassigned pixels
    OtherLand,   // a third territory
    Sea,
};

// What a step into each kind of cell costs, relative to open country.
const double KIND_COST[] = {1.0, 3.0, 30.0, 80.0};

// How hard the road shies away from coasts and foreign borders: a step d cells from
// the nearest one costs (1 + EDGE_AVERSION / (1 + d)) times more.
constexpr double EDGE_AVERSION = 3.0;

// What a step along road already paved costs, as a fraction of the same step on new
// ground, when a road looks for a way to share the network.
constexpr double REUSE_COST = 0.15;

// Cells of the shared routing grid, keyed by row and column.
constexpr qint64 KEY_STRIDE = 1 << 20;

qint64 cellKey(int gx, int gy) { return qint64(gy) * KEY_STRIDE + gx; }

QPointF cellCentre(qint64 key)
{
    return QPointF((key % KEY_STRIDE + 0.5) * GRID, (key / KEY_STRIDE + 0.5) * GRID);
}

QPair<qint64, qint64> linkOf(qint64 a, qint64 b) { return a < b ? qMakePair(a, b) : qMakePair(b, a); }

// The middle of the border between territories a and b, inside rect: the pixels of a
// that have b within BORDER_REACH pixels (the drawn border line between them is ID 0),
// ordered along the border's main direction, and the median one taken, so the point
// is always on the border itself. False if they share no border there.
constexpr int BORDER_REACH = 6;

bool borderMidpoint(const QImage &index, int a, int b, const QRect &rect, QPointF *mid)
{
    const QRect r = rect.intersected(index.rect());
    QVector<QPointF> pts;
    for (int y = r.top(); y <= r.bottom(); ++y) {
        const uchar *row = index.constScanLine(y);
        for (int x = r.left(); x <= r.right(); ++x) {
            if (row[x] != a) continue;
            bool near = false;
            for (int d = 1; d <= BORDER_REACH && !near; ++d) {
                near = (x + d < index.width() && row[x + d] == b) || (x - d >= 0 && row[x - d] == b)
                    || (y + d < index.height() && index.constScanLine(y + d)[x] == b)
                    || (y - d >= 0 && index.constScanLine(y - d)[x] == b);
            }
            if (near) pts << QPointF(x + 0.5, y + 0.5);
        }
    }
    if (pts.size() < 3) return false;

    // Main direction of the border (principal axis of its pixels).
    QPointF c(0, 0);
    for (const QPointF &p : pts) c += p;
    c /= pts.size();
    double sxx = 0, sxy = 0, syy = 0;
    for (const QPointF &p : pts) {
        const QPointF d = p - c;
        sxx += d.x() * d.x();
        sxy += d.x() * d.y();
        syy += d.y() * d.y();
    }
    const double angle = 0.5 * std::atan2(2.0 * sxy, sxx - syy);
    const QPointF axis(std::cos(angle), std::sin(angle));
    std::sort(pts.begin(), pts.end(), [&](const QPointF &p, const QPointF &q) {
        return QPointF::dotProduct(p - c, axis) < QPointF::dotProduct(q - c, axis);
    });
    *mid = pts[pts.size() / 2];
    return true;
}

// How roads swing: control points every SWING_SPACING map pixels along the route,
// pushed alternately left and right by up to SWING_FRACTION of the road's length
// (never more than SWING_MAX pixels).
constexpr double SWING_SPACING = 150.0;
constexpr double SWING_FRACTION = 0.08;
constexpr double SWING_MAX = 28.0;

// A Catmull-Rom spline through the control points (it passes through every one),
// sampled about every `step` map pixels.
QVector<QPointF> catmullRom(const QVector<QPointF> &c, double step)
{
    if (c.size() < 3) return c;
    QVector<QPointF> out{c.first()};
    for (int i = 0; i + 1 < c.size(); ++i) {
        const QPointF p1 = c[i], p2 = c[i + 1];
        const QPointF p0 = i > 0 ? c[i - 1] : 2.0 * p1 - p2;              // mirror past the ends
        const QPointF p3 = i + 2 < c.size() ? c[i + 2] : 2.0 * p2 - p1;
        const int n = std::max(2, static_cast<int>(QLineF(p1, p2).length() / step));
        for (int k = 1; k <= n; ++k) {
            const double t = double(k) / n, t2 = t * t, t3 = t2 * t;
            out << 0.5 * (2.0 * p1 + (p2 - p0) * t + (2.0 * p0 - 5.0 * p1 + 4.0 * p2 - p3) * t2
                          + (3.0 * p1 - p0 - 3.0 * p2 + p3) * t3);
        }
    }
    return out;
}

// ---------- Paving ----------

// Dark basalt paving, as on the Via Appia, so the road stands out from the parchment's
// oranges and greens; pale limestone kerbs outline it like the map's inked borders.
const QVector3D STONE_COLORS[] = {
    QVector3D(0.30f, 0.30f, 0.33f), QVector3D(0.25f, 0.25f, 0.28f), QVector3D(0.36f, 0.35f, 0.36f),
    QVector3D(0.28f, 0.27f, 0.26f), QVector3D(0.33f, 0.32f, 0.35f), QVector3D(0.39f, 0.37f, 0.36f),
};
const QVector3D KERB_COLOR(0.86f, 0.81f, 0.69f);
const QVector3D BED_COLOR(0.13f, 0.12f, 0.11f);   // the gravel bed showing between stones

constexpr float ROAD_WIDTH = 20.0f;    // between the kerbs, map pixels
constexpr int ROWS = 4;                // stones across the road
constexpr float STONE_LENGTH = 5.0f;   // along the road
constexpr float KERB_LENGTH = 7.0f;
constexpr float KERB_WIDTH = 2.4f;
constexpr float BED_STEP = 4.0f;       // length of each piece of the continuous bed

// Position and unit direction at arc length s along a polyline.
struct PathSampler {
    const QVector<QPointF> &pts;
    QVector<double> cumulative;

    explicit PathSampler(const QVector<QPointF> &p) : pts(p)
    {
        cumulative.reserve(p.size());
        double s = 0.0;
        cumulative << 0.0;
        for (int i = 1; i < p.size(); ++i) {
            s += QLineF(p[i - 1], p[i]).length();
            cumulative << s;
        }
    }

    double length() const { return cumulative.isEmpty() ? 0.0 : cumulative.last(); }

    void at(double s, QPointF *pos, QPointF *dir) const
    {
        s = qBound(0.0, s, length());
        int i = static_cast<int>(std::upper_bound(cumulative.begin(), cumulative.end(), s) - cumulative.begin());
        i = qBound(1, i, static_cast<int>(pts.size()) - 1);
        const double seg = cumulative[i] - cumulative[i - 1];
        const double t = seg > 1e-9 ? (s - cumulative[i - 1]) / seg : 0.0;
        *pos = pts[i - 1] + (pts[i] - pts[i - 1]) * t;
        QPointF d = pts[i] - pts[i - 1];
        const double len = std::hypot(d.x(), d.y());
        *dir = len > 1e-9 ? d / len : QPointF(1, 0);
    }
};

} // namespace

void VoxelRoads::Network::add(const Road &road)
{
    const QImage &index = m_index;
    if (index.isNull() || index.format() != QImage::Format_Grayscale8) return;
    const int idA = road.idA, idB = road.idB;
    const QPointF from = road.from, to = road.to;

    // Search a box round the two cities, wide enough for the road to bend round a bay,
    // on the network's shared grid so paved cells line up from road to road.
    const double dist = QLineF(from, to).length();
    const double margin = std::max(250.0, 0.6 * dist);
    const QRectF area = QRectF(from, to).normalized()
                            .adjusted(-margin, -margin, margin, margin)
                            .intersected(QRectF(0, 0, index.width(), index.height()));
    const int gx0 = static_cast<int>(std::floor(area.left() / GRID));
    const int gy0 = static_cast<int>(std::floor(area.top() / GRID));
    const int nx = static_cast<int>(std::ceil(area.right() / GRID)) - gx0;
    const int ny = static_cast<int>(std::ceil(area.bottom() / GRID)) - gy0;
    if (nx < 2 || ny < 2) return;
    const int n = nx * ny;

    auto globalKey = [&](int i) { return cellKey(gx0 + i % nx, gy0 + i / nx); };
    auto cellOf = [&](const QPointF &p) {
        const int cx = qBound(0, static_cast<int>(std::floor(p.x() / GRID)) - gx0, nx - 1);
        const int cy = qBound(0, static_cast<int>(std::floor(p.y() / GRID)) - gy0, ny - 1);
        return cy * nx + cx;
    };

    // Classify every cell by the territory under its centre, and note what is paved.
    QVector<uchar> kind(n);
    QVector<bool> paved(n);
    for (int i = 0; i < n; ++i) {
        const QPointF c = cellCentre(globalKey(i));
        const int x = qBound(0, static_cast<int>(c.x()), index.width() - 1);
        const int y = qBound(0, static_cast<int>(c.y()), index.height() - 1);
        const int id = index.constScanLine(y)[x];
        kind[i] = (id == idA || id == idB) ? Inside
                : id == 0                 ? Seam
                : m_seaIds.contains(id)   ? Sea
                                          : OtherLand;
        paved[i] = m_cells.contains(globalKey(i));
    }

    // Distance (in cells) from each cell to the nearest coast or foreign territory.
    QVector<int> edge(n, INT_MAX);
    std::queue<int> frontier;
    for (int i = 0; i < n; ++i) {
        if (kind[i] == Sea || kind[i] == OtherLand) {
            edge[i] = 0;
            frontier.push(i);
        }
    }
    while (!frontier.empty()) {
        const int i = frontier.front();
        frontier.pop();
        const int cx = i % nx, cy = i / nx;
        const int nb[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
        for (const auto &d : nb) {
            const int x = cx + d[0], y = cy + d[1];
            if (x < 0 || y < 0 || x >= nx || y >= ny) continue;
            const int j = y * nx + x;
            if (edge[j] > edge[i] + 1) {
                edge[j] = edge[i] + 1;
                frontier.push(j);
            }
        }
    }

    // Cheapest way between two points (Dijkstra, 8 neighbors) as cells, or empty if none.
    // With reuse, a step onto road already paved costs only REUSE_COST of the usual.
    auto cheapest = [&](const QPointF &a, const QPointF &b, bool reuse) {
        const int start = cellOf(a), goal = cellOf(b);
        QVector<double> cost(n, std::numeric_limits<double>::infinity());
        QVector<int> prev(n, -1);
        using Item = std::pair<double, int>;
        std::priority_queue<Item, std::vector<Item>, std::greater<Item>> open;
        cost[start] = 0.0;
        open.push({0.0, start});
        while (!open.empty()) {
            const double c = open.top().first;
            const int i = open.top().second;
            open.pop();
            if (c > cost[i]) continue;
            if (i == goal) break;
            const int cx = i % nx, cy = i / nx;
            for (int dy = -1; dy <= 1; ++dy) {
                for (int dx = -1; dx <= 1; ++dx) {
                    if (!dx && !dy) continue;
                    const int x = cx + dx, y = cy + dy;
                    if (x < 0 || y < 0 || x >= nx || y >= ny) continue;
                    const int j = y * nx + x;
                    const double step = (dx && dy) ? M_SQRT2 : 1.0;
                    const double w = (reuse && paved[j])
                        ? REUSE_COST * KIND_COST[kind[j]]
                        : KIND_COST[kind[j]] * (edge[j] == INT_MAX ? 1.0 : 1.0 + EDGE_AVERSION / (1.0 + edge[j]));
                    const double nc = c + step * w;
                    if (nc < cost[j]) {
                        cost[j] = nc;
                        prev[j] = i;
                        open.push({nc, j});
                    }
                }
            }
        }
        QVector<int> path;
        if (goal != start && prev[goal] < 0) return path;
        for (int i = goal; i >= 0; i = prev[i]) {
            path.prepend(i);
            if (i == start) break;
        }
        return path;
    };
    auto newCells = [&](const QVector<int> &path) {
        int count = 0;
        for (int i : path) count += paved[i] ? 0 : 1;
        return count;
    };

    // The road crosses the border at its middle: city to that gate, gate to city. Each
    // leg runs along road already built only where that paves fewer new cells than its
    // own best way would.
    QPointF gate;
    const bool hasGate = borderMidpoint(index, idA, idB, area.toAlignedRect(), &gate);
    const QVector<QPointF> stops = hasGate ? QVector<QPointF>{from, gate, to} : QVector<QPointF>{from, to};
    QVector<QVector<int>> legs;
    for (int k = 0; k + 1 < stops.size(); ++k) {
        const QVector<int> own = cheapest(stops[k], stops[k + 1], false);
        const QVector<int> shared = cheapest(stops[k], stops[k + 1], true);
        if (own.isEmpty()) return;
        const QVector<int> &leg = (!shared.isEmpty() && newCells(shared) < newCells(own)) ? shared : own;
        for (int i : leg) paved[i] = true;   // the next leg may share this one
        legs << leg;
    }

    for (const QVector<int> &leg : legs) {
        for (int k = 0; k < leg.size(); ++k) {
            const qint64 key = globalKey(leg[k]);
            m_cells.insert(key);
            if (k > 0) m_links.insert(linkOf(globalKey(leg[k - 1]), key));
        }
    }
    m_cities.insert(globalKey(cellOf(from)), from);
    m_cities.insert(globalKey(cellOf(to)), to);
    if (hasGate) m_gates.insert(globalKey(cellOf(gate)), gate);
}

QVector<VoxelPieceRenderer::DebrisCube> VoxelRoads::Network::stones() const
{
    QVector<VoxelPieceRenderer::DebrisCube> out;

    // The paved cells as a graph. Its nodes are the cities and the junctions; the
    // stretches of road between them are each smoothed and paved once.
    QHash<qint64, QVector<qint64>> adjacent;
    for (const auto &link : m_links) {
        adjacent[link.first] << link.second;
        adjacent[link.second] << link.first;
    }
    // Prune dead ends that reach no city: where a road went out to a border crossing
    // and came back along the same cells, it leaves a spur that leads nowhere. (The
    // cells stay in the network, so a later road can still use them.)
    QVector<qint64> ends;
    for (auto it = adjacent.cbegin(); it != adjacent.cend(); ++it)
        if (it->size() == 1 && !m_cities.contains(it.key())) ends << it.key();
    while (!ends.isEmpty()) {
        const qint64 k = ends.takeLast();
        const QVector<qint64> nb = adjacent.value(k);
        if (nb.size() != 1 || m_cities.contains(k)) continue;
        adjacent.remove(k);
        QVector<qint64> &other = adjacent[nb[0]];
        other.removeAll(k);
        if (other.isEmpty()) adjacent.remove(nb[0]);
        else if (other.size() == 1 && !m_cities.contains(nb[0])) ends << nb[0];
    }
    QList<qint64> cells = adjacent.keys();
    std::sort(cells.begin(), cells.end());   // the same stretches in the same order every time
    for (auto it = adjacent.begin(); it != adjacent.end(); ++it) std::sort(it->begin(), it->end());

    auto isJunction = [&](qint64 k) { return adjacent.value(k).size() > 2 && !m_cities.contains(k); };
    auto isNode = [&](qint64 k) { return adjacent.value(k).size() != 2 || m_cities.contains(k); };

    QSet<QPair<qint64, qint64>> walked;
    QVector<QVector<qint64>> stretches;
    auto walk = [&](qint64 start, qint64 next) {
        QVector<qint64> chain{start, next};
        walked.insert(linkOf(start, next));
        qint64 prev = start, cur = next;
        while (!isNode(cur) && cur != start) {
            const QVector<qint64> &nb = adjacent[cur];
            const qint64 nxt = nb[0] == prev ? nb[1] : nb[0];
            if (walked.contains(linkOf(cur, nxt))) break;
            walked.insert(linkOf(cur, nxt));
            prev = cur;
            cur = nxt;
            chain << cur;
        }
        stretches << chain;
    };
    for (qint64 k : cells) {
        if (!isNode(k)) continue;
        for (qint64 nb : adjacent[k])
            if (!walked.contains(linkOf(k, nb))) walk(k, nb);
    }
    for (qint64 k : cells) {   // loops with no city or junction on them
        for (qint64 nb : adjacent[k])
            if (!walked.contains(linkOf(k, nb))) walk(k, nb);
    }

    const double junctionTrim = 0.5 * ROAD_WIDTH + KERB_WIDTH + 1.0;
    for (const QVector<qint64> &chain : stretches) {
        QVector<QPointF> pts;
        QVector<int> pinned;   // border crossings the road must pass through exactly
        for (int i = 0; i < chain.size(); ++i) {
            const qint64 k = chain[i];
            if (m_cities.contains(k)) {
                pts << m_cities.value(k);
            } else if (m_gates.contains(k)) {
                pts << m_gates.value(k);
                if (i > 0 && i + 1 < chain.size()) pinned << i;
            } else {
                pts << cellCentre(k);
            }
        }
        const quint32 seed = static_cast<quint32>((chain.first() * 73856093) ^ (chain.last() * 19349663));
        const QVector<QPointF> path = smoothStretch(pts, pinned, seed);
        out += layStones(path, seed,
                         isJunction(chain.first()) ? junctionTrim : 0.0,
                         isJunction(chain.last()) ? junctionTrim : 0.0);
    }
    return out;
}

// Turns a stretch of grid cells into a road that swings: the staircase relaxed (ends and
// border crossings fixed), a few control points along it pushed alternately to either
// side, and a spline through them, the crossings and the ends. A push that would leave
// the territory it starts in shrinks.
QVector<QPointF> VoxelRoads::Network::smoothStretch(const QVector<QPointF> &pts, const QVector<int> &pinned,
                                                    quint32 seed) const
{
    if (pts.size() < 3) return pts;
    QVector<QPointF> guide = pts;
    for (int pass = 0; pass < 6; ++pass) {
        QVector<QPointF> q = guide;
        for (int i = 1; i + 1 < guide.size(); ++i) {
            if (!pinned.contains(i)) q[i] = 0.25 * guide[i - 1] + 0.5 * guide[i] + 0.25 * guide[i + 1];
        }
        guide = q;
    }

    const PathSampler along(guide);
    const double length = along.length();
    std::mt19937 rng(seed);
    std::uniform_real_distribution<double> unit(0.0, 1.0);
    double side = unit(rng) < 0.5 ? -1.0 : 1.0;

    auto idAt = [&](const QPointF &p) {
        const int x = qBound(0, static_cast<int>(p.x()), m_index.width() - 1);
        const int y = qBound(0, static_cast<int>(p.y()), m_index.height() - 1);
        return int(m_index.constScanLine(y)[x]);
    };

    QVector<std::pair<double, QPointF>> controls;
    for (int i : pinned) controls.push_back({along.cumulative[i], guide[i]});
    const int spans = qBound(1, qRound(length / SWING_SPACING), 8);
    const double swing = std::min(SWING_MAX, SWING_FRACTION * length);
    const double keepClear = 0.35 * SWING_SPACING;
    for (int k = 1; k < spans; ++k) {
        const double s = length * k / spans;
        bool nearPin = false;
        for (int i : pinned) nearPin = nearPin || std::abs(along.cumulative[i] - s) < keepClear;
        if (nearPin) continue;
        QPointF p, d;
        along.at(s, &p, &d);
        const QPointF normal(-d.y(), d.x());
        const int home = idAt(p);
        auto stays = [&](const QPointF &q) { const int id = idAt(q); return id == home || id == 0; };
        double push = side * swing * (0.6 + 0.4 * unit(rng));
        while (std::abs(push) > 2.0 && !stays(p + normal * push)) push *= 0.5;
        controls.push_back({s, stays(p + normal * push) ? p + normal * push : p});
        side = -side;
    }
    std::sort(controls.begin(), controls.end(),
              [](const std::pair<double, QPointF> &a, const std::pair<double, QPointF> &b) { return a.first < b.first; });

    QVector<QPointF> c{pts.first()};
    for (const auto &control : controls) c << control.second;
    c << pts.last();
    return catmullRom(c, 3.0);
}

QVector<VoxelPieceRenderer::DebrisCube> VoxelRoads::layStones(const QVector<QPointF> &path, quint32 seed,
                                                             double kerbTrimStart, double kerbTrimEnd)
{
    QVector<VoxelPieceRenderer::DebrisCube> stones;
    if (path.size() < 2) return stones;

    const PathSampler sampler(path);
    const double total = sampler.length();
    if (total < 1.0) return stones;

    std::mt19937 rng(seed);
    auto rnd = [&rng](float a, float b) { return std::uniform_real_distribution<float>(a, b)(rng); };

    auto place = [&](double s, float across, float length, float width, float height, const QVector3D &color) {
        QPointF p, d;
        sampler.at(s, &p, &d);
        const QPointF normal(-d.y(), d.x());
        const QPointF c = p + normal * across;

        VoxelPieceRenderer::DebrisCube stone;
        stone.pos = QVector3D(float(c.x()), float(c.y()), 0.5f * height + rnd(0.0f, 0.15f));
        // Lie along the road, set a little crooked and not quite flat.
        const float heading = qRadiansToDegrees(std::atan2(float(d.y()), float(d.x()))) + rnd(-7.0f, 7.0f);
        stone.rotation = QQuaternion::fromAxisAndAngle(0, 0, 1, heading)
                       * QQuaternion::fromAxisAndAngle(1, 0, 0, rnd(-4.0f, 4.0f))
                       * QQuaternion::fromAxisAndAngle(0, 1, 0, rnd(-4.0f, 4.0f));
        stone.size = 1.0f;
        stone.stretch = QVector3D(length, width, height);
        stone.color = color * rnd(0.92f, 1.06f);
        stone.glow = false;
        stone.brightness = 1.0f;
        stones << stone;
    };

    // The bed: a low dark band under the whole road, so the joints between stones read
    // as dark mortar rather than showing the map through. Pieces overlap so curves stay closed.
    for (double s = 0.5 * BED_STEP; s < total + 0.5 * BED_STEP; s += BED_STEP) {
        QPointF p, d;
        sampler.at(std::min(s, total), &p, &d);
        VoxelPieceRenderer::DebrisCube bed;
        bed.pos = QVector3D(float(p.x()), float(p.y()), 0.2f);
        bed.rotation = QQuaternion::fromAxisAndAngle(0, 0, 1, qRadiansToDegrees(std::atan2(float(d.y()), float(d.x()))));
        bed.size = 1.0f;
        bed.stretch = QVector3D(BED_STEP * 1.6f, ROAD_WIDTH + 2.0f * KERB_WIDTH, 0.4f);
        bed.color = BED_COLOR;
        bed.glow = false;
        bed.brightness = 1.0f;
        stones << bed;
    }

    // The paving: ROWS stones across, each row offset half a stone from the next.
    const float rowWidth = ROAD_WIDTH / ROWS;
    const int courses = static_cast<int>(total / STONE_LENGTH) + 1;
    for (int course = 0; course < courses; ++course) {
        for (int row = 0; row < ROWS; ++row) {
            const double s = (course + (row % 2 ? 1.0 : 0.5)) * STONE_LENGTH + rnd(-0.2f, 0.2f);
            if (s > total - 0.5) continue;
            if (rnd(0.0f, 1.0f) < 0.04f) continue;   // a stone gone missing
            const float across = (row - (ROWS - 1) / 2.0f) * rowWidth + rnd(-0.25f, 0.25f);
            const QVector3D color = STONE_COLORS[std::uniform_int_distribution<int>(0, 5)(rng)];
            place(s, across, STONE_LENGTH * rnd(0.82f, 0.92f), rowWidth * rnd(0.80f, 0.90f),
                  rnd(0.9f, 1.3f), color);
        }
    }

    // Kerbs: long pale limestone blocks standing a little proud of the paving. They stop
    // short of a junction, so they do not run across the road joining there.
    for (double s = 0.5 * KERB_LENGTH; s < total - 0.5; s += KERB_LENGTH) {
        if (s < kerbTrimStart || s > total - kerbTrimEnd) continue;
        for (int side : {-1, 1}) {
            place(s + rnd(-0.3f, 0.3f), side * (0.5f * ROAD_WIDTH + 0.5f * KERB_WIDTH + 0.2f),
                  KERB_LENGTH * 0.92f, KERB_WIDTH, rnd(1.6f, 2.0f), KERB_COLOR);
        }
    }
    return stones;
}

// ---------- Sea routes ----------

namespace {
constexpr int SEA_GRID = 8;             // map pixels per cell of the sea chart
constexpr float SEA_COST = 1.0f;        // a step across open water
constexpr float SEAM_COST = 2.0f;       // a drawn line: a coast or the edge of a sea zone
constexpr float LAND_COST = 60.0f;      // over land: only where a beached galley must
constexpr float COAST_AVERSION = 4.0f;  // a step d cells off the land costs (1 + this / (1 + d)) more
constexpr int SEA_SMOOTHING = 8;        // relaxing passes over the cell path
constexpr int SEA_CONTROL_STEP = 4;     // cells between the spline's control points
}

VoxelRoads::SeaChart::SeaChart(const QImage &index, const QSet<int> &seaIds)
{
    if (index.isNull() || index.format() != QImage::Format_Grayscale8) return;
    m_nx = (index.width() + SEA_GRID - 1) / SEA_GRID;
    m_ny = (index.height() + SEA_GRID - 1) / SEA_GRID;
    const int n = m_nx * m_ny;

    // What lies under each cell's centre, and how far each cell is from land.
    QVector<uchar> land(n);
    m_cost.resize(n);
    for (int cy = 0; cy < m_ny; ++cy) {
        const int y = qMin(index.height() - 1, cy * SEA_GRID + SEA_GRID / 2);
        const uchar *row = index.constScanLine(y);
        for (int cx = 0; cx < m_nx; ++cx) {
            const int id = row[qMin(index.width() - 1, cx * SEA_GRID + SEA_GRID / 2)];
            const int i = cy * m_nx + cx;
            land[i] = id != 0 && !seaIds.contains(id);
            m_cost[i] = land[i] ? LAND_COST : id == 0 ? SEAM_COST : SEA_COST;
        }
    }
    QVector<int> dist(n, INT_MAX);
    std::queue<int> frontier;
    for (int i = 0; i < n; ++i) {
        if (land[i]) {
            dist[i] = 0;
            frontier.push(i);
        }
    }
    while (!frontier.empty()) {
        const int i = frontier.front();
        frontier.pop();
        const int cx = i % m_nx, cy = i / m_nx;
        const int nb[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
        for (const auto &d : nb) {
            const int x = cx + d[0], y = cy + d[1];
            if (x < 0 || y < 0 || x >= m_nx || y >= m_ny) continue;
            const int j = y * m_nx + x;
            if (dist[j] > dist[i] + 1) {
                dist[j] = dist[i] + 1;
                frontier.push(j);
            }
        }
    }
    for (int i = 0; i < n; ++i) {
        if (!land[i] && dist[i] != INT_MAX) m_cost[i] *= 1.0f + COAST_AVERSION / (1.0f + dist[i]);
    }
}

QVector<QPointF> VoxelRoads::SeaChart::route(const QPointF &from, const QPointF &to) const
{
    const QVector<QPointF> straight{from, to};
    if (isNull()) return straight;
    const int n = m_nx * m_ny;
    auto cellOf = [&](const QPointF &p) {
        const int cx = qBound(0, static_cast<int>(p.x() / SEA_GRID), m_nx - 1);
        const int cy = qBound(0, static_cast<int>(p.y() / SEA_GRID), m_ny - 1);
        return cy * m_nx + cx;
    };
    const int start = cellOf(from), goal = cellOf(to);
    if (start == goal) return straight;

    // Cheapest way by sea (A* with straight-line distance, which never overestimates).
    const QPointF goalCentre((goal % m_nx + 0.5) * SEA_GRID, (goal / m_nx + 0.5) * SEA_GRID);
    auto estimate = [&](int i) {
        return std::hypot((i % m_nx + 0.5) * SEA_GRID - goalCentre.x(), (i / m_nx + 0.5) * SEA_GRID - goalCentre.y())
               / SEA_GRID * SEA_COST;
    };
    QVector<double> cost(n, std::numeric_limits<double>::infinity());
    QVector<int> prev(n, -1);
    using Item = std::pair<double, int>;
    std::priority_queue<Item, std::vector<Item>, std::greater<Item>> open;
    cost[start] = 0.0;
    open.push({estimate(start), start});
    while (!open.empty()) {
        const int i = open.top().second;
        const double f = open.top().first;
        open.pop();
        if (f - estimate(i) > cost[i] + 1e-9) continue;
        if (i == goal) break;
        const int cx = i % m_nx, cy = i / m_nx;
        for (int dy = -1; dy <= 1; ++dy) {
            for (int dx = -1; dx <= 1; ++dx) {
                if (!dx && !dy) continue;
                const int x = cx + dx, y = cy + dy;
                if (x < 0 || y < 0 || x >= m_nx || y >= m_ny) continue;
                const int j = y * m_nx + x;
                const double nc = cost[i] + ((dx && dy) ? M_SQRT2 : 1.0) * m_cost[j];
                if (nc < cost[j]) {
                    cost[j] = nc;
                    prev[j] = i;
                    open.push({nc + estimate(j), j});
                }
            }
        }
    }
    if (prev[goal] < 0) return straight;

    QVector<QPointF> path;
    for (int i = goal; i >= 0; i = prev[i]) {
        path.prepend(QPointF((i % m_nx + 0.5) * SEA_GRID, (i / m_nx + 0.5) * SEA_GRID));
        if (i == start) break;
    }
    path.first() = from;
    path.last() = to;

    // Take out the staircase, then run a spline through every few points.
    for (int pass = 0; pass < SEA_SMOOTHING; ++pass) {
        QVector<QPointF> q = path;
        for (int i = 1; i + 1 < path.size(); ++i) q[i] = 0.25 * path[i - 1] + 0.5 * path[i] + 0.25 * path[i + 1];
        path = q;
    }
    QVector<QPointF> controls{path.first()};
    for (int i = SEA_CONTROL_STEP; i + SEA_CONTROL_STEP / 2 < path.size() - 1; i += SEA_CONTROL_STEP) controls << path[i];
    controls << path.last();
    return catmullRom(controls, 4.0);
}
