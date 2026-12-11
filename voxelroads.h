#ifndef VOXELROADS_H
#define VOXELROADS_H

#include <QHash>
#include <QImage>
#include <QPair>
#include <QPointF>
#include <QSet>
#include <QVector>

#include "voxelpiecerenderer.h"

/**
 * @brief Roads as Roman paving: routed over the land as one network, laid stone by stone.
 *
 * A Network is built up road by road. Each road between two cities in neighboring
 * territories walks a coarse grid over the territory index image, where a step costs
 * more the closer it runs to a coast or a third territory, and much more on water or in
 * another territory. The cheapest way therefore winds through the two territories,
 * keeping inland, and crosses the border between them once, at the middle of their
 * shared border (city to that gate, gate to city).
 *
 * Roads merge: each leg is also routed with road already built made cheap, and that way
 * is taken when it paves fewer new cells than the leg's own best way. Where roads join
 * or cross there is a junction.
 *
 * stones() splits the paved network at the cities and junctions. Each stretch between
 * them is relaxed, a few control points along it are pushed alternately to either side
 * (never off the territory) and a Catmull-Rom spline is run through them and any border
 * crossing, so the road swings in easy S-bends. Each stretch is paved once.
 *
 * layStones() paves a curve: rows of slightly irregular dark basalt stones on a dark
 * gravel bed, staggered like brickwork across the road, between two kerbs of long pale
 * limestone blocks. Stones vary a little in size, height, tilt and color, and a few are
 * missing, so the road looks worn and hand-laid. The same seed always lays the same stones.
 *
 * Everything is in map pixels (x east, y south, z up), as VoxelPieceRenderer draws it.
 */
namespace VoxelRoads {

struct Road {
    int idA = 0;      // territory of the city at `from`
    QPointF from;
    int idB = 0;      // territory of the city at `to`
    QPointF to;
};

class Network
{
public:
    Network() = default;
    // index: Format_Grayscale8, one territory ID per map pixel (0 = none).
    // seaIds: IDs of sea territories.
    Network(const QImage &index, const QSet<int> &seaIds) : m_index(index), m_seaIds(seaIds) {}

    // Routes a road and adds it to the network, sharing road already built where that
    // paves less. Roads added in a different order can give a different network.
    void add(const Road &road);

    // Routing cells paved so far (each GRID map pixels square).
    int pavedCells() const { return m_cells.size(); }

    // Every stretch of the network, paved.
    QVector<VoxelPieceRenderer::DebrisCube> stones() const;

private:
    QVector<QPointF> smoothStretch(const QVector<QPointF> &pts, const QVector<int> &pinned, quint32 seed) const;

    QImage m_index;
    QSet<int> m_seaIds;
    QSet<qint64> m_cells;                   // paved cells
    QSet<QPair<qint64, qint64>> m_links;    // steps between paved cells (smaller key first)
    QHash<qint64, QPointF> m_cities;        // cell -> the city's exact point
    QHash<qint64, QPointF> m_gates;         // cell -> the exact border crossing
};

// A chart of the seas for galleys: route() finds a way by water between two points (going
// round the land, keeping off the coast where it can) as a smooth curve. Building the
// chart walks the whole index once; keep it and reuse it.
class SeaChart
{
public:
    SeaChart() = default;
    SeaChart(const QImage &index, const QSet<int> &seaIds);
    bool isNull() const { return m_nx == 0; }
    // A curve from `from` to `to` (map pixels); a straight line if there is no chart.
    QVector<QPointF> route(const QPointF &from, const QPointF &to) const;

private:
    int m_nx = 0, m_ny = 0;
    QVector<float> m_cost;   // cost of a step into each cell
};

// kerbTrimStart / kerbTrimEnd: lengths at each end left without kerbs (at a junction).
QVector<VoxelPieceRenderer::DebrisCube> layStones(const QVector<QPointF> &path, quint32 seed,
                                                 double kerbTrimStart = 0.0, double kerbTrimEnd = 0.0);

}

#endif // VOXELROADS_H
