#ifndef VOXELDEBRIS_H
#define VOXELDEBRIS_H

#include <QVector>
#include <QVector3D>
#include <QQuaternion>

#include "voxelpiecerenderer.h"

/**
 * @brief Breaks destroyed voxel pieces apart and lets the voxels fall under gravity.
 *
 * Every shell voxel of the piece becomes a loose cube. The piece collapses: each cube
 * drops from where it was, with only a slight outward drift and hop, so they land in a
 * small heap. They fall ballistically (gravity plus a little air drag) and tumble slowly;
 * each cube shrinks into the ground as soon as it lands, so nothing lingers. Over water
 * they sink instead.
 *
 * All positions are in map space (x east, y south, z up, map pixels), as the renderer
 * draws them. Speeds and gravity are given in voxels and scaled by the piece's voxel size,
 * so a piece collapses the same way at any icon size.
 *
 * Pure CPU simulation: call step() once per frame and hand cubes() to the renderer.
 */
class VoxelDebris
{
public:
    // Breaks apart a piece whose shell voxels (from VoxelPieceRenderer::worldVoxels) are
    // given. voxelSize: edge of one voxel in map pixels. overWater: debris sinks on landing.
    // Collapse lets the voxels drop where they are (a piece killed in combat); Blast
    // throws them high and wide with a burst of embers (a city blown up).
    enum class Style { Collapse, Blast };
    void explode(const QVector<VoxelPieceRenderer::WorldVoxel> &voxels, float voxelSize,
                 float brightness, bool overWater, Style style = Style::Collapse);

    // Advances the simulation by dt seconds. Returns true while anything is left.
    bool step(float dt);

    bool isEmpty() const { return m_particles.isEmpty(); }
    void clear();

    // The cubes to draw this frame (rebuilt by step()).
    const QVector<VoxelPieceRenderer::DebrisCube> &cubes() const { return m_cubes; }

private:
    struct Particle {
        QVector3D pos;          // map pixels
        QVector3D vel;          // map pixels / s
        QQuaternion rotation;
        QQuaternion restRotation;   // face-down orientation it settles into once grounded
        float restYaw = 0.0f;       // heading of that orientation about the vertical
        QVector3D spinAxis;
        float spinRate;         // rad / s
        float size;             // cube edge, map pixels
        float voxelSize;        // the piece's voxel size (scales gravity)
        QVector3D color;
        bool glow;
        float brightness;
        float age = 0.0f;
        float lifetime;         // seconds before it starts shrinking away
        float fadeTime;         // seconds to shrink to nothing
        bool spark = false;     // glowing ember: light gravity, short life, shrinks as it goes
        bool overWater = false;
        bool grounded = false;
        float sinkAge = -1.0f;  // >= 0 once it has hit the water
    };

    void rebuildCubes();

    QVector<Particle> m_particles;
    QVector<VoxelPieceRenderer::DebrisCube> m_cubes;

    static constexpr int MAX_PARTICLES = 40000;
};

#endif // VOXELDEBRIS_H
