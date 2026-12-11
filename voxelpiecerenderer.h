#ifndef VOXELPIECERENDERER_H
#define VOXELPIECERENDERER_H

#include <QOpenGLFunctions>
#include <QOpenGLExtraFunctions>
#include <QOpenGLShaderProgram>
#include <QQuaternion>
#include <QVector3D>
#include <QOpenGLBuffer>
#include <QOpenGLVertexArrayObject>
#include <QMatrix4x4>
#include <QVector>
#include <limits>
#include <QColor>
#include <QPointF>
#include <QSize>

#include "voxelpieces.h"

/**
 * @brief Draws the voxel game pieces on the OpenGL map.
 *
 * Each piece type is sculpted once (VoxelPieces::build) and turned into a mesh of
 * its exposed cube faces. Pieces are drawn in map pixel space, standing up out of
 * the flat map: a tilted orthographic view (seen from the south, VoxelPieces::ELEVATION_DEGREES
 * above the ground) squashes height onto the map's y axis, and a depth value from
 * each voxel's distance to the viewer lets nearer pieces hide farther ones.
 *
 * The caller passes the same zoom/pan matrix used to show the map, so pieces are
 * rendered at screen resolution and stay sharp when zoomed in.
 *
 * All methods except the constructor need the widget's GL context to be current.
 */
class VoxelPieceRenderer : protected QOpenGLFunctions
{
public:
    struct Instance {
        VoxelPieceKind kind;
        QPointF mapPos;      // where the piece stands, in map pixels
        float sizePx;        // the icon size this piece replaces, in map pixels
        QColor teamColor;    // owner's color (tints every TEAM voxel)
        float brightness;    // 1 = full, < 1 dims pieces whose owner is not on turn
        // Which way the piece faces, degrees: 0 faces south (toward the viewer), 90 east.
        // NaN (the default) uses the kind's usual three-quarter turn.
        float yawDegrees = std::numeric_limits<float>::quiet_NaN();
        float lift = 0.0f;   // map pixels above the ground it stands on (e.g. a galley's deck)
        float hop = 0.0f;    // map pixels it is jumping, above that; its shadow stays on the ground
        // Seconds into waving its arms threateningly (sword overhead, shield thrust out);
        // negative (the default) stands at rest. Soldiers only: others have no arms.
        float brandish = -1.0f;
    };

    // One loose cube (a piece's debris, or a paving stone), in map space: x east, y south
    // (map pixels), z up (map pixels above the ground).
    struct DebrisCube {
        QVector3D pos;
        QQuaternion rotation;
        float size;          // cube edge, map pixels
        QVector3D color;     // sRGB, team tint already applied
        bool glow;           // unlit
        float brightness;
        QVector3D stretch = QVector3D(1, 1, 1);   // per-axis scale before rotation (slabs)
    };

    // A voxel of a placed piece, in the same map space as DebrisCube.
    struct WorldVoxel {
        QVector3D pos;
        QVector3D color;     // sRGB, team tint applied
        bool glow;
    };

    VoxelPieceRenderer() = default;
    ~VoxelPieceRenderer() = default;

    void initialize();
    void cleanup();
    bool isReady() const { return m_ready; }

    // mvp: the map's zoom/pan matrix (map NDC -> screen NDC). The caller must have a
    // depth buffer bound; this enables and disables GL_DEPTH_TEST itself.
    // debris: loose cubes from destroyed pieces, drawn with the same view and depth.
    void render(const QVector<Instance> &instances, const QVector<DebrisCube> &debris,
                const QMatrix4x4 &mvp, const QSize &mapSize);

    // The paving stones of every road (see VoxelRoads), kept on the GPU and drawn with
    // the pieces until replaced. GL context must be current.
    void setRoadStones(const QVector<DebrisCube> &stones);
    bool hasRoadStones() const { return m_roadCount > 0; }

    // The outer shell of a placed piece (every voxel with a visible face), posed exactly as
    // render() draws it. voxelSize receives the edge of one voxel in map pixels.
    // Needs initialize() to have run; GL context not needed.
    QVector<WorldVoxel> worldVoxels(const Instance &inst, float *voxelSize = nullptr) const;

    // The voxel team color to use for a player id ('A'..'F'): richer than the flat
    // border colors so shading reads on cloth and shields.
    static QColor teamColorForPlayer(QChar playerId);

    // Voxel units that span one icon size for a kind (its size on the map is sizePx / this).
    static float unitsPerIcon(VoxelPieceKind kind);

private:
    struct Mesh {
        QOpenGLVertexArrayObject vao;
        QOpenGLBuffer vbo{QOpenGLBuffer::VertexBuffer};
        int vertexCount = 0;
        QVector<QMatrix4x4> bones;   // rest pose of each bone
        int armL = -1, armR = -1;    // bone indices of the arms, if it has them
        float unitsPerIcon = 24.0f;  // voxel units that span one icon size
        float yawDegrees = 30.0f;    // which way the piece faces on the map
        float shadowRadius = 8.0f;   // ground shadow radius, in voxel units
        QVector<int> shell;          // voxels with at least one visible face
    };

    static constexpr int MAX_BONES = 8;
    // The bones for an instance: the rest pose, with the arms swung when it brandishes.
    static QVector<QMatrix4x4> posedBones(const Mesh &mesh, const Instance &inst);

    void buildMesh(VoxelPieceKind kind, Mesh &mesh);
    void buildDebrisBuffers();
    void setupCubeBatch(QOpenGLVertexArrayObject &vao, QOpenGLBuffer &instanceVbo);
    static void packCubes(const QVector<DebrisCube> &cubes, QVector<float> &out);
    void renderDebris(const QVector<DebrisCube> &debris);
    static constexpr int CUBE_FLOATS = 16;   // per-instance floats (see setupCubeBatch)
    QOpenGLVertexArrayObject m_roadVao;
    QOpenGLBuffer m_roadInstanceVbo{QOpenGLBuffer::VertexBuffer};
    int m_roadCount = 0;
    bool buildShaders();
    static QMatrix4x4 orientFor(const Mesh &mesh, float sizePx, float yawDegrees);

    QOpenGLExtraFunctions *m_extra = nullptr;   // instancing (GL 3.3)
    QOpenGLShaderProgram *m_debrisShader = nullptr;
    QOpenGLVertexArrayObject m_debrisVao;
    QOpenGLBuffer m_cubeVbo{QOpenGLBuffer::VertexBuffer};
    QOpenGLBuffer m_debrisInstanceVbo{QOpenGLBuffer::VertexBuffer};
    QVector<float> m_debrisScratch;

    bool m_ready = false;
    QOpenGLShaderProgram *m_voxelShader = nullptr;
    QOpenGLShaderProgram *m_shadowShader = nullptr;
    QOpenGLVertexArrayObject m_shadowVao;
    QOpenGLBuffer m_shadowVbo{QOpenGLBuffer::VertexBuffer};
    Mesh m_meshes[static_cast<int>(VoxelPieceKind::Count)];
};

#endif // VOXELPIECERENDERER_H
