#ifndef VOXELPIECERENDERER_H
#define VOXELPIECERENDERER_H

#include <QOpenGLFunctions>
#include <QOpenGLShaderProgram>
#include <QOpenGLBuffer>
#include <QOpenGLVertexArrayObject>
#include <QMatrix4x4>
#include <QVector>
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
    };

    VoxelPieceRenderer() = default;
    ~VoxelPieceRenderer() = default;

    void initialize();
    void cleanup();
    bool isReady() const { return m_ready; }

    // mvp: the map's zoom/pan matrix (map NDC -> screen NDC). The caller must have a
    // depth buffer bound; this enables and disables GL_DEPTH_TEST itself.
    void render(const QVector<Instance> &instances, const QMatrix4x4 &mvp, const QSize &mapSize);

    // The voxel team color to use for a player id ('A'..'F'): richer than the flat
    // border colors so shading reads on cloth and shields.
    static QColor teamColorForPlayer(QChar playerId);

private:
    struct Mesh {
        QOpenGLVertexArrayObject vao;
        QOpenGLBuffer vbo{QOpenGLBuffer::VertexBuffer};
        int vertexCount = 0;
        QVector<QMatrix4x4> bones;   // rest pose of each bone
        float unitsPerIcon = 24.0f;  // voxel units that span one icon size
        float yawDegrees = 30.0f;    // which way the piece faces on the map
        float shadowRadius = 8.0f;   // ground shadow radius, in voxel units
    };

    static constexpr int MAX_BONES = 8;

    void buildMesh(VoxelPieceKind kind, Mesh &mesh);
    bool buildShaders();

    bool m_ready = false;
    QOpenGLShaderProgram *m_voxelShader = nullptr;
    QOpenGLShaderProgram *m_shadowShader = nullptr;
    QOpenGLVertexArrayObject m_shadowVao;
    QOpenGLBuffer m_shadowVbo{QOpenGLBuffer::VertexBuffer};
    Mesh m_meshes[static_cast<int>(VoxelPieceKind::Count)];
};

#endif // VOXELPIECERENDERER_H
