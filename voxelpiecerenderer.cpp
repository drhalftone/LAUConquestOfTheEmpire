#include "voxelpiecerenderer.h"

#include <QDebug>
#include <QFile>
#include <QSet>
#include <QVector2D>
#include <QVector3D>
#include <QtMath>

#include <cmath>

namespace {

QString loadSource(const QString &resourcePath)
{
    QFile file(resourcePath);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        qWarning() << "VoxelPieceRenderer: failed to open shader" << resourcePath;
        return QString();
    }
    return QString::fromUtf8(file.readAll());
}

bool linkProgram(QOpenGLShaderProgram *program, const QString &vertPath, const QString &fragPath)
{
    const QString vert = loadSource(vertPath), frag = loadSource(fragPath);
    if (vert.isEmpty() || frag.isEmpty()) return false;
    if (!program->addShaderFromSourceCode(QOpenGLShader::Vertex, vert)) {
        qWarning() << "VoxelPieceRenderer: vertex shader failed" << vertPath << program->log();
        return false;
    }
    if (!program->addShaderFromSourceCode(QOpenGLShader::Fragment, frag)) {
        qWarning() << "VoxelPieceRenderer: fragment shader failed" << fragPath << program->log();
        return false;
    }
    if (!program->link()) {
        qWarning() << "VoxelPieceRenderer: link failed" << program->log();
        return false;
    }
    return true;
}

// How each piece sits on the map.
struct PieceLayout {
    float unitsPerIcon;  // voxel units that span one icon size (bigger = smaller piece)
    float shadowRadius;  // voxel units
};

PieceLayout layoutFor(VoxelPieceKind kind)
{
    switch (kind) {
        case VoxelPieceKind::Legionary:   return {22.0f, 6.0f};
        case VoxelPieceKind::Centurion:   return {22.0f, 6.0f};
        case VoxelPieceKind::Caesar:      return {22.0f, 6.0f};
        case VoxelPieceKind::Eques:       return {30.0f, 11.0f};
        case VoxelPieceKind::Onager:      return {24.0f, 11.0f};
        case VoxelPieceKind::Galley:      return {32.0f, 15.0f};
        case VoxelPieceKind::City:        return {25.0f, 13.5f};
        case VoxelPieceKind::WalledCity:  return {27.0f, 14.5f};
        case VoxelPieceKind::BurningCity: return {25.0f, 13.5f};
        case VoxelPieceKind::Count:       break;
    }
    return {24.0f, 8.0f};
}

} // namespace

QColor VoxelPieceRenderer::teamColorForPlayer(QChar playerId)
{
    return VoxelPieces::teamColor(playerId);
}

void VoxelPieceRenderer::initialize()
{
    if (m_ready) return;
    initializeOpenGLFunctions();

    if (!buildShaders()) {
        cleanup();
        return;
    }

    // A unit quad for the soft ground shadows.
    const float corners[] = {-1.0f, -1.0f, 1.0f, -1.0f, 1.0f, 1.0f, -1.0f, 1.0f};
    m_shadowVao.create();
    m_shadowVao.bind();
    m_shadowVbo.create();
    m_shadowVbo.bind();
    m_shadowVbo.allocate(corners, sizeof(corners));
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 2 * sizeof(float), nullptr);
    m_shadowVao.release();
    m_shadowVbo.release();

    for (int k = 0; k < static_cast<int>(VoxelPieceKind::Count); ++k)
        buildMesh(static_cast<VoxelPieceKind>(k), m_meshes[k]);

    m_ready = true;
    qDebug() << "VoxelPieceRenderer: voxel piece meshes built";
}

bool VoxelPieceRenderer::buildShaders()
{
    m_voxelShader = new QOpenGLShaderProgram();
    if (!linkProgram(m_voxelShader, ":/shaders/shaders/voxel.vert", ":/shaders/shaders/voxel.frag"))
        return false;
    m_shadowShader = new QOpenGLShaderProgram();
    if (!linkProgram(m_shadowShader, ":/shaders/shaders/voxelshadow.vert", ":/shaders/shaders/voxelshadow.frag"))
        return false;
    return true;
}

void VoxelPieceRenderer::buildMesh(VoxelPieceKind kind, Mesh &mesh)
{
    const VoxelModel &model = VoxelPieces::model(kind);
    const PieceLayout layout = layoutFor(kind);
    mesh.unitsPerIcon = layout.unitsPerIcon;
    mesh.yawDegrees = VoxelPieces::yawDegrees(kind);
    mesh.shadowRadius = layout.shadowRadius;

    // Vertex: position (3), normal (3), color (3), flags (1), bone (1).
    constexpr int STRIDE = 11;
    QVector<float> data;
    const QVector<VoxelFace> faces = VoxelPieces::exposedFaces(model);
    data.reserve(faces.size() * 6 * STRIDE);

    for (const VoxelFace &f : faces) {
        const Voxel &v = model.voxels.at(f.voxel);
        const QVector3D pivot = model.pivots.value(v.bone);
        const float centre[3] = {v.x - pivot.x(), v.y - pivot.y(), v.z - pivot.z()};
        const float flags = (v.glow ? 1.0f : 0.0f) + (v.team ? 2.0f : 0.0f);
        float normal[3] = {0.0f, 0.0f, 0.0f};
        normal[f.axis] = static_cast<float>(f.sign);
        const int u = (f.axis + 1) % 3, w = (f.axis + 2) % 3;

        auto addCorner = [&](float su, float sw) {
            float p[3] = {centre[0], centre[1], centre[2]};
            p[f.axis] += 0.5f * f.sign;
            p[u] += 0.5f * su;
            p[w] += 0.5f * sw;
            data << p[0] << p[1] << p[2]
                 << normal[0] << normal[1] << normal[2]
                 << v.r << v.g << v.b
                 << flags << static_cast<float>(v.bone);
        };
        addCorner(-1, -1); addCorner(1, -1); addCorner(1, 1);
        addCorner(-1, -1); addCorner(1, 1); addCorner(-1, 1);
    }

    mesh.bones = VoxelPieces::restPose(model);
    if (mesh.bones.size() > MAX_BONES) {
        qWarning() << "VoxelPieceRenderer: model has more bones than" << MAX_BONES;
        mesh.bones.resize(MAX_BONES);
    }

    mesh.vertexCount = data.size() / STRIDE;

    mesh.vao.create();
    mesh.vao.bind();
    mesh.vbo.create();
    mesh.vbo.bind();
    mesh.vbo.allocate(data.constData(), static_cast<int>(data.size() * sizeof(float)));
    const int stride = STRIDE * sizeof(float);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride, nullptr);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void *>(3 * sizeof(float)));
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(2, 3, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void *>(6 * sizeof(float)));
    glEnableVertexAttribArray(3);
    glVertexAttribPointer(3, 1, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void *>(9 * sizeof(float)));
    glEnableVertexAttribArray(4);
    glVertexAttribPointer(4, 1, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void *>(10 * sizeof(float)));
    mesh.vao.release();
    mesh.vbo.release();
}

void VoxelPieceRenderer::cleanup()
{
    for (Mesh &mesh : m_meshes) {
        mesh.vbo.destroy();
        mesh.vao.destroy();
        mesh.vertexCount = 0;
    }
    m_shadowVbo.destroy();
    m_shadowVao.destroy();
    delete m_voxelShader;
    m_voxelShader = nullptr;
    delete m_shadowShader;
    m_shadowShader = nullptr;
    m_ready = false;
}

void VoxelPieceRenderer::render(const QVector<Instance> &instances, const QMatrix4x4 &mvp, const QSize &mapSize)
{
    if (!m_ready || instances.isEmpty() || mapSize.isEmpty()) return;

    const float elev = qDegreesToRadians(VoxelPieces::ELEVATION_DEGREES);
    const float cosE = std::cos(elev), sinE = std::sin(elev);
    const QVector2D mapSizeV(mapSize.width(), mapSize.height());

    // --- Soft ground shadows, under everything, offset away from the light ---
    glDisable(GL_DEPTH_TEST);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    m_shadowShader->bind();
    m_shadowShader->setUniformValue("mvp", mvp);
    m_shadowShader->setUniformValue("mapSize", mapSizeV);
    m_shadowVao.bind();
    for (const Instance &inst : instances) {
        const Mesh &mesh = m_meshes[static_cast<int>(inst.kind)];
        const float px = inst.sizePx / mesh.unitsPerIcon;
        const float r = mesh.shadowRadius * px;
        const QVector2D centre(inst.mapPos.x() + 0.2f * r, inst.mapPos.y() + 0.1f * r);
        m_shadowShader->setUniformValue("center", centre);
        m_shadowShader->setUniformValue("radius", QVector2D(r, r * sinE));
        glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
    }
    m_shadowVao.release();
    m_shadowShader->release();
    glDisable(GL_BLEND);

    // --- The pieces ---
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);
    glDepthMask(GL_TRUE);
    glClear(GL_DEPTH_BUFFER_BIT);

    // Map axes: x east, y south, z up. Key light from the north-west and high, a cool
    // rim from the east.
    const QVector3D keyDir = QVector3D(-0.45f, 0.30f, 0.84f).normalized();
    const QVector3D rimDir = QVector3D(0.70f, 0.20f, 0.35f).normalized();

    m_voxelShader->bind();
    m_voxelShader->setUniformValue("mvp", mvp);
    m_voxelShader->setUniformValue("mapSize", mapSizeV);
    m_voxelShader->setUniformValue("cosElev", cosE);
    m_voxelShader->setUniformValue("sinElev", sinE);
    m_voxelShader->setUniformValue("keyDir", keyDir);
    m_voxelShader->setUniformValue("rimDir", rimDir);

    for (const Instance &inst : instances) {
        Mesh &mesh = m_meshes[static_cast<int>(inst.kind)];
        if (mesh.vertexCount == 0) continue;

        // Model axes (x forward, y the figure's left, z up) onto map axes, scaled to map
        // pixels. Forward is (sin a, cos a): a = 0 faces south, toward the viewer.
        const float s = inst.sizePx / mesh.unitsPerIcon;
        const float a = qDegreesToRadians(mesh.yawDegrees);
        const float sa = std::sin(a), ca = std::cos(a);
        const QMatrix4x4 orient(sa * s,  ca * s, 0.0f, 0.0f,
                                ca * s, -sa * s, 0.0f, 0.0f,
                                0.0f,    0.0f,   s,    0.0f,
                                0.0f,    0.0f,   0.0f, 1.0f);

        m_voxelShader->setUniformValue("orient", orient);
        m_voxelShader->setUniformValue("basePos", QVector2D(inst.mapPos));
        m_voxelShader->setUniformValue("teamColor", QVector3D(inst.teamColor.redF(), inst.teamColor.greenF(), inst.teamColor.blueF()));
        m_voxelShader->setUniformValue("brightness", inst.brightness);
        m_voxelShader->setUniformValueArray("bones", mesh.bones.constData(), mesh.bones.size());

        mesh.vao.bind();
        glDrawArrays(GL_TRIANGLES, 0, mesh.vertexCount);
        mesh.vao.release();
    }

    m_voxelShader->release();
    glDisable(GL_DEPTH_TEST);
}
