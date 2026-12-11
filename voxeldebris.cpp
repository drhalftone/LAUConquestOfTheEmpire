#include "voxeldebris.h"

#include <QRandomGenerator>
#include <QtMath>

#include <cmath>

namespace {

// Physics, in voxels (multiplied by the piece's voxel size in map pixels).
constexpr float GRAVITY = 110.0f;          // voxels / s^2
constexpr float AIR_DRAG = 0.6f;           // 1/s
constexpr float BLAST_MIN = 1.0f;          // outward drift from the piece's middle, voxels / s
constexpr float BLAST_MAX = 4.0f;
constexpr float LIFT_MIN = 0.0f;           // small upward hop as it breaks apart, voxels / s
constexpr float LIFT_MAX = 3.0f;
constexpr float WIDE_BLAST_MIN = 20.0f;    // a blast (a city blown up): outward speed, voxels / s
constexpr float WIDE_BLAST_MAX = 55.0f;
constexpr float WIDE_LIFT_MIN = 25.0f;     // and upward kick, voxels / s
constexpr float WIDE_LIFT_MAX = 70.0f;
constexpr float VANISH_TIME = 0.25f;       // seconds for a landed cube to shrink away
constexpr float BOUNCE_FRICTION = 0.6f;    // fraction of ground speed kept on landing
constexpr float GROUND_FRICTION = 5.0f;    // 1/s, sliding to a stop
constexpr float SINK_TIME = 0.6f;          // seconds to sink out of sight in water
constexpr float SPARK_GRAVITY = 0.25f;     // sparks float: fraction of full gravity

float rand01()
{
    return static_cast<float>(QRandomGenerator::global()->generateDouble());
}

float randRange(float lo, float hi)
{
    return lo + (hi - lo) * rand01();
}

QVector3D randomUnit()
{
    for (;;) {
        QVector3D v(randRange(-1, 1), randRange(-1, 1), randRange(-1, 1));
        const float len = v.length();
        if (len > 0.05f && len <= 1.0f) return v / len;
    }
}

// The 24 ways a cube can lie flat on the ground, so settled debris rests face down.
const QVector<QQuaternion> &restingOrientations()
{
    static QVector<QQuaternion> result;
    if (result.isEmpty()) {
        // Which face points up (6), then a quarter-turn about vertical (4).
        const QQuaternion ups[6] = {
            QQuaternion(),
            QQuaternion::fromAxisAndAngle(1, 0, 0, 180),
            QQuaternion::fromAxisAndAngle(1, 0, 0, 90),
            QQuaternion::fromAxisAndAngle(1, 0, 0, -90),
            QQuaternion::fromAxisAndAngle(0, 1, 0, 90),
            QQuaternion::fromAxisAndAngle(0, 1, 0, -90),
        };
        for (const QQuaternion &up : ups) {
            for (int k = 0; k < 4; ++k) {
                result << (QQuaternion::fromAxisAndAngle(0, 0, 1, 90.0f * k) * up).normalized();
            }
        }
    }
    return result;
}

QQuaternion nearestResting(const QQuaternion &q, float yawDegrees)
{
    // Keep the cube's current heading roughly: snap within the 24, then turn by the yaw
    // it already has about the vertical, so a pile does not all line up with the map.
    const QQuaternion yaw = QQuaternion::fromAxisAndAngle(0, 0, 1, yawDegrees);
    const QQuaternion local = yaw.conjugated() * q;
    QQuaternion best;
    float bestDot = -1.0f;
    for (const QQuaternion &r : restingOrientations()) {
        const float d = std::abs(QQuaternion::dotProduct(local, r));
        if (d > bestDot) { bestDot = d; best = r; }
    }
    return (yaw * best).normalized();
}

} // namespace

void VoxelDebris::explode(const QVector<VoxelPieceRenderer::WorldVoxel> &voxels, float voxelSize,
                          float brightness, bool overWater, Style style)
{
    if (voxels.isEmpty() || voxelSize <= 0.0f) return;

    // The piece comes apart and its voxels drop where they are, drifting a little
    // outward from its middle so they scatter in a small heap rather than a column.
    QVector3D centre;
    for (const auto &v : voxels) centre += v.pos;
    centre /= static_cast<float>(voxels.size());

    // Every cube of this piece lies at the same random heading once it settles.
    const float restYaw = randRange(0.0f, 90.0f);

    for (const auto &v : voxels) {
        Particle p;
        p.pos = v.pos;
        QVector3D out = v.pos - centre;
        out = out.length() > 1e-3f ? out.normalized() : randomUnit();
        QVector3D vel;
        if (style == Style::Blast) {
            // A charge under the middle: everything flies out and up, the high parts hardest.
            const QVector3D fromBase = v.pos - QVector3D(centre.x(), centre.y(), 0.0f);
            out = fromBase.length() > 1e-3f ? fromBase.normalized() : randomUnit();
            vel = out * randRange(WIDE_BLAST_MIN, WIDE_BLAST_MAX);
            vel += QVector3D(randRange(-8.0f, 8.0f), randRange(-8.0f, 8.0f), randRange(WIDE_LIFT_MIN, WIDE_LIFT_MAX));
        } else {
            vel = out * randRange(BLAST_MIN, BLAST_MAX);
            vel.setZ(0.0f);
            vel += QVector3D(randRange(-1.5f, 1.5f), randRange(-1.5f, 1.5f), randRange(LIFT_MIN, LIFT_MAX));
        }
        p.vel = vel * voxelSize;
        p.rotation = QQuaternion::fromAxisAndAngle(0, 0, 1, restYaw);
        p.restYaw = restYaw;
        p.spinAxis = randomUnit();
        p.spinRate = style == Style::Blast ? randRange(6.0f, 16.0f)    // flung, spinning hard
                                           : randRange(1.0f, 4.0f);    // a slow tumble on the way down
        p.size = voxelSize;
        p.voxelSize = voxelSize;
        p.color = v.color;
        p.glow = v.glow;
        p.brightness = brightness;
        p.lifetime = randRange(3.0f, 4.5f);
        p.fadeTime = 0.8f;
        p.overWater = overWater;
        m_particles.append(p);
    }

    // Glowing embers go with a blast; a collapsing piece just falls apart.
    const int sparks = style == Style::Blast ? qBound(40, static_cast<int>(voxels.size()) / 6, 160) : 0;
    static const QVector3D emberColors[3] = {
        QVector3D(1.0f, 0.85f, 0.30f), QVector3D(1.0f, 0.50f, 0.10f), QVector3D(1.0f, 0.95f, 0.70f),
    };
    for (int i = 0; i < sparks; ++i) {
        Particle p;
        p.pos = centre + randomUnit() * voxelSize * 2.0f;
        QVector3D dir = randomUnit();
        dir.setZ(std::abs(dir.z()) * 0.8f + 0.2f);
        p.vel = dir.normalized() * randRange(25.0f, 60.0f) * voxelSize;
        p.rotation = QQuaternion::fromAxisAndAngle(randomUnit(), randRange(0, 360));
        p.spinAxis = randomUnit();
        p.spinRate = randRange(6.0f, 18.0f);
        p.size = voxelSize * randRange(0.5f, 0.9f);
        p.voxelSize = voxelSize;
        p.color = emberColors[i % 3];
        p.glow = true;
        p.brightness = 1.0f;
        p.lifetime = randRange(0.35f, 0.8f);
        p.fadeTime = 0.0f;
        p.spark = true;
        m_particles.append(p);
    }

    // Keep the newest debris if a huge battle goes past the cap.
    if (m_particles.size() > MAX_PARTICLES) {
        m_particles.remove(0, m_particles.size() - MAX_PARTICLES);
    }
    rebuildCubes();
}

bool VoxelDebris::step(float dt)
{
    if (m_particles.isEmpty()) return false;
    dt = qBound(0.0f, dt, 0.05f);   // a stalled frame should not fling debris through the ground

    const float drag = std::exp(-AIR_DRAG * dt);
    const float slide = std::exp(-GROUND_FRICTION * dt);
    const float settleBlend = 1.0f - std::exp(-10.0f * dt);

    int kept = 0;
    for (int i = 0; i < m_particles.size(); ++i) {
        Particle p = m_particles[i];
        p.age += dt;

        const float g = GRAVITY * p.voxelSize * (p.spark ? SPARK_GRAVITY : 1.0f);

        if (p.spark) {
            p.vel.setZ(p.vel.z() - g * dt);
            p.vel *= drag;
            p.pos += p.vel * dt;
            p.rotation = (QQuaternion::fromAxisAndAngle(p.spinAxis, qRadiansToDegrees(p.spinRate * dt)) * p.rotation).normalized();
            if (p.age >= p.lifetime || p.pos.z() < 0.0f) continue;
        } else if (p.sinkAge >= 0.0f) {
            // Hit the water: slip under, drifting a little.
            p.sinkAge += dt;
            p.pos += QVector3D(p.vel.x(), p.vel.y(), -4.0f * p.voxelSize) * dt;
            p.vel *= slide;
            if (p.sinkAge >= SINK_TIME) continue;
        } else if (!p.grounded) {
            // Ballistic flight: gravity, a little air drag, tumbling.
            p.vel.setZ(p.vel.z() - g * dt);
            p.vel *= drag;
            p.pos += p.vel * dt;
            p.rotation = (QQuaternion::fromAxisAndAngle(p.spinAxis, qRadiansToDegrees(p.spinRate * dt)) * p.rotation).normalized();

            const float half = 0.5f * p.size;
            if (p.pos.z() < half && p.vel.z() < 0.0f) {
                if (p.overWater) {
                    p.pos.setZ(half);
                    p.vel = QVector3D(p.vel.x() * 0.2f, p.vel.y() * 0.2f, 0.0f);
                    p.sinkAge = 0.0f;
                } else {
                    // It lands and vanishes: no bounce, it shrinks into the ground at once.
                    p.pos.setZ(half);
                    p.vel = QVector3D(p.vel.x() * BOUNCE_FRICTION, p.vel.y() * BOUNCE_FRICTION, 0.0f);
                    p.grounded = true;
                    p.spinRate = 0.0f;
                    p.restRotation = nearestResting(p.rotation, p.restYaw);
                    p.lifetime = p.age;
                    p.fadeTime = VANISH_TIME;
                }
            }
        } else {
            // On the ground: slide to a stop and tip over onto a face.
            p.vel.setX(p.vel.x() * slide);
            p.vel.setY(p.vel.y() * slide);
            p.pos.setX(p.pos.x() + p.vel.x() * dt);
            p.pos.setY(p.pos.y() + p.vel.y() * dt);
            p.pos.setZ(0.5f * p.size);
            p.rotation = QQuaternion::slerp(p.rotation, p.restRotation, settleBlend).normalized();

            if (p.age >= p.lifetime + p.fadeTime) continue;
        }

        m_particles[kept++] = p;
    }
    m_particles.resize(kept);

    rebuildCubes();
    return !m_particles.isEmpty();
}

void VoxelDebris::clear()
{
    m_particles.clear();
    m_cubes.clear();
}

void VoxelDebris::rebuildCubes()
{
    m_cubes.clear();
    m_cubes.reserve(m_particles.size());
    for (const Particle &p : m_particles) {
        float scale = 1.0f;
        if (p.spark) {
            scale = 1.0f - p.age / p.lifetime;
        } else if (p.sinkAge >= 0.0f) {
            scale = 1.0f - p.sinkAge / SINK_TIME;
        } else if (p.age > p.lifetime && p.fadeTime > 0.0f) {
            scale = 1.0f - (p.age - p.lifetime) / p.fadeTime;
        }
        if (scale <= 0.01f) continue;

        VoxelPieceRenderer::DebrisCube c;
        c.pos = p.pos;
        // Shrinking cubes stay on the ground rather than floating above it.
        if (p.grounded) c.pos.setZ(0.5f * p.size * scale);
        c.rotation = p.rotation;
        c.size = p.size * scale;
        c.color = p.color;
        c.glow = p.glow;
        c.brightness = p.brightness;
        m_cubes.append(c);
    }
}
