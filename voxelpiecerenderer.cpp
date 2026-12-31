#include "voxelpiecerenderer.h"

#include <QDebug>
#include <QFile>
#include <QOpenGLContext>
#include <QSet>
#include <QVector2D>
#include <QVector3D>
#include <QtMath>

#include <algorithm>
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
        case VoxelPieceKind::IncomeMarker: return {40.0f, 7.0f};   // a player's banner on the income track (taller with its crossbar)
        default:                          break;   // dialog icons are never on the map
        case VoxelPieceKind::Count:       break;
    }
    return {24.0f, 8.0f};
}

} // namespace

QColor VoxelPieceRenderer::teamColorForPlayer(QChar playerId)
{
    return VoxelPieces::teamColor(playerId);
}

float VoxelPieceRenderer::unitsPerIcon(VoxelPieceKind kind)
{
    return layoutFor(kind).unitsPerIcon;
}

void VoxelPieceRenderer::initialize()
{
    if (m_ready) return;
    initializeOpenGLFunctions();
    m_extra = QOpenGLContext::currentContext() ? QOpenGLContext::currentContext()->extraFunctions() : nullptr;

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

    for (int k = 0; k < static_cast<int>(VoxelPieceKind::Count); ++k) {
        const VoxelPieceKind kind = static_cast<VoxelPieceKind>(k);
        if (VoxelPieces::isMapPiece(kind) || kind == VoxelPieceKind::IncomeMarker)   // also on the map
            buildMesh(kind, m_meshes[k]);
    }
    buildDebrisBuffers();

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
    // Debris is optional: without it pieces still draw, they just vanish when destroyed.
    m_debrisShader = new QOpenGLShaderProgram();
    if (!linkProgram(m_debrisShader, ":/shaders/shaders/voxeldebris.vert", ":/shaders/shaders/voxel.frag")) {
        delete m_debrisShader;
        m_debrisShader = nullptr;
    }
    return true;
}

void VoxelPieceRenderer::buildDebrisBuffers()
{
    if (!m_debrisShader || !m_extra) return;

    // A unit cube: 6 faces x 2 triangles, position (3) + normal (3).
    QVector<float> cube;
    cube.reserve(36 * 6);
    for (int axis = 0; axis < 3; ++axis) {
        for (int sign = -1; sign <= 1; sign += 2) {
            const int u = (axis + 1) % 3, w = (axis + 2) % 3;
            auto corner = [&](float su, float sw) {
                float p[3] = {0.0f, 0.0f, 0.0f};
                float n[3] = {0.0f, 0.0f, 0.0f};
                p[axis] = 0.5f * sign;
                p[u] = 0.5f * su;
                p[w] = 0.5f * sw;
                n[axis] = static_cast<float>(sign);
                cube << p[0] << p[1] << p[2] << n[0] << n[1] << n[2];
            };
            corner(-1, -1); corner(1, -1); corner(1, 1);
            corner(-1, -1); corner(1, 1); corner(-1, 1);
        }
    }

    m_cubeVbo.create();
    m_cubeVbo.bind();
    m_cubeVbo.allocate(cube.constData(), static_cast<int>(cube.size() * sizeof(float)));
    m_cubeVbo.release();

    // Two instanced batches share the cube: flying debris (rewritten every frame) and
    // the road paving (rewritten only when the roads change).
    m_debrisInstanceVbo.setUsagePattern(QOpenGLBuffer::StreamDraw);
    setupCubeBatch(m_debrisVao, m_debrisInstanceVbo);
    m_roadInstanceVbo.setUsagePattern(QOpenGLBuffer::StaticDraw);
    setupCubeBatch(m_roadVao, m_roadInstanceVbo);
}

void VoxelPieceRenderer::setupCubeBatch(QOpenGLVertexArrayObject &vao, QOpenGLBuffer &instanceVbo)
{
    vao.create();
    vao.bind();

    m_cubeVbo.bind();
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 6 * sizeof(float), nullptr);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 6 * sizeof(float), reinterpret_cast<void *>(3 * sizeof(float)));

    // Per cube: center (3), rotation (4), size (1), color (3), glow + brightness (2), stretch (3).
    instanceVbo.create();
    instanceVbo.bind();
    const int stride = CUBE_FLOATS * sizeof(float);
    const struct { GLuint loc; GLint count; int offset; } attribs[] = {
        {2, 3, 0}, {3, 4, 3}, {4, 1, 7}, {5, 3, 8}, {6, 2, 11}, {7, 3, 13},
    };
    for (const auto &a : attribs) {
        glEnableVertexAttribArray(a.loc);
        glVertexAttribPointer(a.loc, a.count, GL_FLOAT, GL_FALSE, stride,
                              reinterpret_cast<void *>(a.offset * sizeof(float)));
        m_extra->glVertexAttribDivisor(a.loc, 1);
    }

    vao.release();
    instanceVbo.release();
    m_cubeVbo.release();
}

void VoxelPieceRenderer::packCubes(const QVector<DebrisCube> &cubes, QVector<float> &out)
{
    out.resize(cubes.size() * CUBE_FLOATS);
    float *o = out.data();
    for (const DebrisCube &d : cubes) {
        *o++ = d.pos.x(); *o++ = d.pos.y(); *o++ = d.pos.z();
        *o++ = d.rotation.x(); *o++ = d.rotation.y(); *o++ = d.rotation.z(); *o++ = d.rotation.scalar();
        *o++ = d.size;
        *o++ = d.color.x(); *o++ = d.color.y(); *o++ = d.color.z();
        *o++ = d.glow ? 1.0f : 0.0f;
        *o++ = d.brightness;
        *o++ = d.stretch.x(); *o++ = d.stretch.y(); *o++ = d.stretch.z();
    }
}

void VoxelPieceRenderer::setRoadStones(const QVector<DebrisCube> &stones)
{
    m_roadCount = 0;
    if (!m_ready || !m_debrisShader || !m_extra) return;
    QVector<float> data;
    packCubes(stones, data);
    m_roadInstanceVbo.bind();
    m_roadInstanceVbo.allocate(data.constData(), static_cast<int>(data.size() * sizeof(float)));
    m_roadInstanceVbo.release();
    m_roadCount = stones.size();
}

QMatrix4x4 VoxelPieceRenderer::orientFor(const Mesh &mesh, float sizePx, float yawDegrees)
{
    // Model axes (x forward, y the figure's left, z up) onto map axes, scaled to map
    // pixels. Forward is (sin a, cos a): a = 0 faces south, toward the viewer.
    const float s = sizePx / mesh.unitsPerIcon;
    const float a = qDegreesToRadians(std::isnan(yawDegrees) ? mesh.yawDegrees : yawDegrees);
    const float sa = std::sin(a), ca = std::cos(a);
    return QMatrix4x4(sa * s,  ca * s, 0.0f, 0.0f,
                      ca * s, -sa * s, 0.0f, 0.0f,
                      0.0f,    0.0f,   s,    0.0f,
                      0.0f,    0.0f,   0.0f, 1.0f);
}

QVector<VoxelPieceRenderer::WorldVoxel> VoxelPieceRenderer::worldVoxels(const Instance &inst, float *voxelSize) const
{
    QVector<WorldVoxel> result;
    const Mesh &mesh = m_meshes[static_cast<int>(inst.kind)];
    if (voxelSize) *voxelSize = inst.sizePx / mesh.unitsPerIcon;
    if (mesh.shell.isEmpty()) return result;

    const VoxelModel &model = VoxelPieces::model(inst.kind);
    const QMatrix4x4 orient = orientFor(mesh, inst.sizePx, inst.yawDegrees);
    const QVector3D team(inst.teamColor.redF(), inst.teamColor.greenF(), inst.teamColor.blueF());
    const float sinE = std::sin(qDegreesToRadians(VoxelPieces::ELEVATION_DEGREES));
    const QVector<QMatrix4x4> bones = posedBones(mesh, inst);   // debris flies from the pose it died in

    result.reserve(mesh.shell.size());
    for (int index : mesh.shell) {
        const Voxel &v = model.voxels.at(index);
        const QVector3D pivot = model.pivots.value(v.bone);
        const QMatrix4x4 bone = bones.value(v.bone);
        const QVector3D local = bone.map(QVector3D(v.x, v.y, v.z) - pivot);
        const QVector3D w = orient.map(local);

        WorldVoxel out;
        // Debris is drawn with ground y as is, the piece with y foreshortened about its
        // base (voxel.vert): foreshorten here so each cube starts exactly where its voxel was.
        out.pos = QVector3D(inst.mapPos.x() + w.x(), inst.mapPos.y() + w.y() * sinE, w.z() + inst.lift + inst.hop);
        out.color = QVector3D(v.r, v.g, v.b);
        if (v.team) out.color *= team;
        out.glow = v.glow;
        result.append(out);
    }
    return result;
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

    // The shell (voxels with a visible face) is what flies apart when the piece is destroyed.
    QSet<int> shell;
    for (const VoxelFace &f : faces) shell.insert(f.voxel);
    mesh.shell = QVector<int>(shell.begin(), shell.end());
    std::sort(mesh.shell.begin(), mesh.shell.end());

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
    mesh.armL = model.boneNames.indexOf(QStringLiteral("armL"));
    mesh.armR = model.boneNames.indexOf(QStringLiteral("armR"));
    if (mesh.armL >= mesh.bones.size()) mesh.armL = -1;
    if (mesh.armR >= mesh.bones.size()) mesh.armR = -1;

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
        mesh.shell.clear();
    }
    m_debrisInstanceVbo.destroy();
    m_roadInstanceVbo.destroy();
    m_cubeVbo.destroy();
    m_debrisVao.destroy();
    m_roadVao.destroy();
    m_roadCount = 0;
    delete m_debrisShader;
    m_debrisShader = nullptr;
    m_extra = nullptr;
    m_shadowVbo.destroy();
    m_shadowVao.destroy();
    delete m_voxelShader;
    m_voxelShader = nullptr;
    delete m_shadowShader;
    m_shadowShader = nullptr;
    m_ready = false;
}

void VoxelPieceRenderer::render(const QVector<Instance> &instances, const QVector<DebrisCube> &debris,
                                const QMatrix4x4 &mvp, const QSize &mapSize)
{
    if (!m_ready || (instances.isEmpty() && debris.isEmpty() && m_roadCount == 0) || mapSize.isEmpty()) return;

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
        if (inst.lift > 0.5f) continue;   // aboard a galley: the hull's shadow covers it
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

        const QMatrix4x4 orient = orientFor(mesh, inst.sizePx, inst.yawDegrees);

        m_voxelShader->setUniformValue("orient", orient);
        m_voxelShader->setUniformValue("basePos", QVector2D(inst.mapPos));
        m_voxelShader->setUniformValue("lift", inst.lift + inst.hop);
        m_voxelShader->setUniformValue("teamColor", QVector3D(inst.teamColor.redF(), inst.teamColor.greenF(), inst.teamColor.blueF()));
        m_voxelShader->setUniformValue("brightness", inst.brightness);
        const QVector<QMatrix4x4> bones = posedBones(mesh, inst);
        m_voxelShader->setUniformValueArray("bones", bones.constData(), bones.size());

        mesh.vao.bind();
        glDrawArrays(GL_TRIANGLES, 0, mesh.vertexCount);
        mesh.vao.release();
    }

    m_voxelShader->release();

    // --- Road paving and debris from destroyed pieces, in the same depth as the pieces ---
    if ((!debris.isEmpty() || m_roadCount > 0) && m_debrisShader && m_extra) {
        m_debrisShader->bind();
        m_debrisShader->setUniformValue("mvp", mvp);
        m_debrisShader->setUniformValue("mapSize", mapSizeV);
        m_debrisShader->setUniformValue("cosElev", cosE);
        m_debrisShader->setUniformValue("sinElev", sinE);
        m_debrisShader->setUniformValue("keyDir", keyDir);
        m_debrisShader->setUniformValue("rimDir", rimDir);
        if (m_roadCount > 0) {
            m_roadVao.bind();
            m_extra->glDrawArraysInstanced(GL_TRIANGLES, 0, 36, static_cast<GLsizei>(m_roadCount));
            m_roadVao.release();
        }
        if (!debris.isEmpty()) renderDebris(debris);
        m_debrisShader->release();
    }

    glDisable(GL_DEPTH_TEST);
}

void VoxelPieceRenderer::renderDebris(const QVector<DebrisCube> &debris)
{
    packCubes(debris, m_debrisScratch);

    m_debrisVao.bind();
    m_debrisInstanceVbo.bind();
    m_debrisInstanceVbo.allocate(m_debrisScratch.constData(),
                                 static_cast<int>(m_debrisScratch.size() * sizeof(float)));
    m_extra->glDrawArraysInstanced(GL_TRIANGLES, 0, 36, static_cast<GLsizei>(debris.size()));
    m_debrisInstanceVbo.release();
    m_debrisVao.release();
}

QVector<QMatrix4x4> VoxelPieceRenderer::posedBones(const Mesh &mesh, const Instance &inst)
{
    if (inst.brandish < 0.0f || (mesh.armL < 0 && mesh.armR < 0)) return mesh.bones;

    // A soldier faces +x with his arms hanging from the shoulders (the bone pivots).
    // Turning an arm about y (the shoulder line) by a negative angle swings it forward
    // and up: past -90 the hand is above the shoulder.
    const double t = inst.brandish;
    const double TWO_PI = 6.283185307179586;
    QVector<QMatrix4x4> bones = mesh.bones;
    if (mesh.armR >= 0) {   // the sword hand, shaken overhead
        const double pitch = -(120.0 + 35.0 * std::sin(TWO_PI * 2.6 * t));
        const double sway = 18.0 * std::sin(TWO_PI * 1.3 * t + 0.7);
        bones[mesh.armR].rotate(static_cast<float>(pitch), 0.0f, 1.0f, 0.0f);
        bones[mesh.armR].rotate(static_cast<float>(sway), 1.0f, 0.0f, 0.0f);
    }
    if (mesh.armL >= 0) {   // the shield hand, thrust out in time with the sword
        const double pitch = -(35.0 + 20.0 * std::sin(TWO_PI * 2.6 * t + 1.9));
        bones[mesh.armL].rotate(static_cast<float>(pitch), 0.0f, 1.0f, 0.0f);
    }
    return bones;
}
