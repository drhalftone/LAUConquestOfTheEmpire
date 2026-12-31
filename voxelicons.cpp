#include "voxelicons.h"

#include <QFileInfo>
#include <QGuiApplication>
#include <QHash>
#include <QVector3D>
#include <QtMath>

#include <algorithm>
#include <cmath>
#include <limits>

namespace {

// Supersampling factor: pieces are drawn this many times larger, then scaled down
// smoothly, which antialiases the cube edges.
constexpr int SUPERSAMPLE = 3;

struct Tri {
    float x[3], y[3], d[3];  // projected position and nearness (bigger = closer)
    QRgb color;
};

QRgb shade(const Voxel &v, const QVector3D &normal, const QColor &team)
{
    // Lighting as in shaders/voxel.vert (map axes: x east, y south, z up).
    static const QVector3D keyDir = QVector3D(-0.45f, 0.30f, 0.84f).normalized();
    static const QVector3D rimDir = QVector3D(0.70f, 0.20f, 0.35f).normalized();

    float r = v.r, g = v.g, b = v.b;
    if (v.team) {
        r *= team.redF();
        g *= team.greenF();
        b *= team.blueF();
    }
    if (!v.glow) {
        const float key = std::max(QVector3D::dotProduct(normal, keyDir), 0.0f);
        const float rim = std::max(QVector3D::dotProduct(normal, rimDir), 0.0f);
        const float k = 0.42f + 0.72f * key + 0.22f * rim;
        r *= k;
        g *= k;
        b *= k;
    }
    auto to8 = [](float c) { return qBound(0, qRound(c * 255.0f), 255); };
    return qRgba(to8(r), to8(g), to8(b), 255);
}

QImage renderPiece(VoxelPieceKind kind, const QColor &team, int size)
{
    const VoxelModel &model = VoxelPieces::model(kind);
    const QVector<VoxelFace> faces = VoxelPieces::exposedFaces(model);
    const QVector<QMatrix4x4> pose = VoxelPieces::restPose(model);

    const float yaw = qDegreesToRadians(VoxelPieces::yawDegrees(kind));
    const float sa = std::sin(yaw), ca = std::cos(yaw);
    const float elev = qDegreesToRadians(VoxelPieces::iconElevationDegrees(kind));
    const float cosE = std::cos(elev), sinE = std::sin(elev);

    // Model axes (x forward, y the figure's left, z up) onto map axes, as the map renderer.
    auto toMap = [&](const QVector3D &m) {
        return QVector3D(m.x() * sa + m.y() * ca, m.x() * ca - m.y() * sa, m.z());
    };

    // Project every exposed face into two triangles.
    QVector<Tri> tris;
    tris.reserve(faces.size() * 2);
    float minX = std::numeric_limits<float>::max(), maxX = -minX, minY = minX, maxY = -minX;

    for (const VoxelFace &f : faces) {
        const Voxel &v = model.voxels.at(f.voxel);
        const QMatrix4x4 &bone = pose.at(v.bone);
        const QVector3D pivot = model.pivots.value(v.bone);
        const float centre[3] = {v.x - pivot.x(), v.y - pivot.y(), v.z - pivot.z()};

        float n[3] = {0.0f, 0.0f, 0.0f};
        n[f.axis] = static_cast<float>(f.sign);
        const QVector3D normal = toMap(bone.mapVector(QVector3D(n[0], n[1], n[2]))).normalized();
        const QRgb color = shade(v, normal, team);

        const int u = (f.axis + 1) % 3, w = (f.axis + 2) % 3;
        float px[4], py[4], pd[4];
        const float corners[4][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1}};
        for (int c = 0; c < 4; ++c) {
            float p[3] = {centre[0], centre[1], centre[2]};
            p[f.axis] += 0.5f * f.sign;
            p[u] += 0.5f * corners[c][0];
            p[w] += 0.5f * corners[c][1];
            const QVector3D m = toMap(bone.map(QVector3D(p[0], p[1], p[2])));
            px[c] = m.x();
            py[c] = m.y() * sinE - m.z() * cosE;
            pd[c] = m.y() * cosE + m.z() * sinE;
            minX = std::min(minX, px[c]);
            maxX = std::max(maxX, px[c]);
            minY = std::min(minY, py[c]);
            maxY = std::max(maxY, py[c]);
        }
        tris.append(Tri{{px[0], px[1], px[2]}, {py[0], py[1], py[2]}, {pd[0], pd[1], pd[2]}, color});
        tris.append(Tri{{px[0], px[2], px[3]}, {py[0], py[2], py[3]}, {pd[0], pd[2], pd[3]}, color});
    }

    const int W = size * SUPERSAMPLE;
    QImage img(W, W, QImage::Format_ARGB32_Premultiplied);
    img.fill(Qt::transparent);
    if (tris.isEmpty()) return img.scaled(size, size);

    // Fit the piece in the square with a small margin, centred.
    const float pad = 0.06f * W;
    const float scale = (W - 2.0f * pad) / std::max(maxX - minX, maxY - minY);
    const float offX = W / 2.0f - (minX + maxX) / 2.0f * scale;
    const float offY = W / 2.0f - (minY + maxY) / 2.0f * scale;

    // Z-buffered triangle fill.
    QVector<float> depth(W * W, -std::numeric_limits<float>::max());
    for (const Tri &t : tris) {
        float x[3], y[3];
        for (int i = 0; i < 3; ++i) {
            x[i] = t.x[i] * scale + offX;
            y[i] = t.y[i] * scale + offY;
        }
        const float area = (x[1] - x[0]) * (y[2] - y[0]) - (y[1] - y[0]) * (x[2] - x[0]);
        if (std::abs(area) < 1e-6f) continue;

        const int x0 = std::max(0, static_cast<int>(std::floor(std::min({x[0], x[1], x[2]}))));
        const int x1 = std::min(W - 1, static_cast<int>(std::ceil(std::max({x[0], x[1], x[2]}))));
        const int y0 = std::max(0, static_cast<int>(std::floor(std::min({y[0], y[1], y[2]}))));
        const int y1 = std::min(W - 1, static_cast<int>(std::ceil(std::max({y[0], y[1], y[2]}))));

        for (int py = y0; py <= y1; ++py) {
            QRgb *line = reinterpret_cast<QRgb *>(img.scanLine(py));
            const float sy = py + 0.5f;
            for (int px = x0; px <= x1; ++px) {
                const float sx = px + 0.5f;
                // Barycentric weights (edge functions), normalised by the signed area.
                const float w0 = ((x[2] - x[1]) * (sy - y[1]) - (y[2] - y[1]) * (sx - x[1])) / area;
                const float w1 = ((x[0] - x[2]) * (sy - y[2]) - (y[0] - y[2]) * (sx - x[2])) / area;
                const float w2 = 1.0f - w0 - w1;
                if (w0 < 0.0f || w1 < 0.0f || w2 < 0.0f) continue;
                const float d = w0 * t.d[0] + w1 * t.d[1] + w2 * t.d[2];
                float &zb = depth[py * W + px];
                if (d <= zb) continue;
                zb = d;
                line[px] = t.color;
            }
        }
    }

    // A thin dark outline round the silhouette, so the piece reads on any background.
    QVector<uchar> solid(W * W, 0);
    for (int py = 0; py < W; ++py) {
        const QRgb *line = reinterpret_cast<const QRgb *>(img.constScanLine(py));
        for (int px = 0; px < W; ++px) solid[py * W + px] = qAlpha(line[px]) ? 1 : 0;
    }
    // Dilate the silhouette by R pixels (rows, then columns) and paint the ring.
    const int R = SUPERSAMPLE;
    QVector<uchar> rows(W * W, 0);
    for (int py = 0; py < W; ++py) {
        for (int px = 0; px < W; ++px) {
            if (!solid[py * W + px]) continue;
            for (int xx = std::max(0, px - R); xx <= std::min(W - 1, px + R); ++xx) rows[py * W + xx] = 1;
        }
    }
    const QRgb outline = qPremultiply(qRgba(24, 18, 12, 170));
    for (int py = 0; py < W; ++py) {
        QRgb *line = reinterpret_cast<QRgb *>(img.scanLine(py));
        for (int px = 0; px < W; ++px) {
            if (solid[py * W + px]) continue;
            for (int yy = std::max(0, py - R); yy <= std::min(W - 1, py + R); ++yy) {
                if (rows[yy * W + px]) {
                    line[px] = outline;
                    break;
                }
            }
        }
    }

    return img.scaled(size, size, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
}

QString cacheKey(VoxelPieceKind kind, QChar playerId, int size)
{
    return QStringLiteral("%1|%2|%3").arg(static_cast<int>(kind)).arg(playerId.isNull() ? QChar('-') : playerId).arg(size);
}

} // namespace

QImage VoxelIcons::image(VoxelPieceKind kind, QChar playerId, int size)
{
    static QHash<QString, QImage> cache;
    size = qMax(8, size);
    const QString key = cacheKey(kind, playerId, size);
    auto it = cache.constFind(key);
    if (it != cache.constEnd()) return it.value();
    const QImage img = renderPiece(kind, VoxelPieces::teamColor(playerId), size);
    cache.insert(key, img);
    return img;
}

QPixmap VoxelIcons::pixmap(VoxelPieceKind kind, QChar playerId, int size)
{
    static QHash<QString, QPixmap> cache;
    size = qMax(8, size);
    const QString key = cacheKey(kind, playerId, size);
    auto it = cache.constFind(key);
    if (it != cache.constEnd()) return it.value();
    const QPixmap pm = QPixmap::fromImage(image(kind, playerId, size));
    cache.insert(key, pm);
    return pm;
}

QIcon VoxelIcons::icon(VoxelPieceKind kind, QChar playerId)
{
    QIcon result;
    for (int s : {32, 64, 128}) result.addPixmap(pixmap(kind, playerId, s));
    return result;
}

bool VoxelIcons::kindForPath(const QString &resourcePath, VoxelPieceKind *kind)
{
    // "infantryIcon", or "infantryIcon_red" for the per-player variants.
    const QString base = QFileInfo(resourcePath).completeBaseName().section(QLatin1Char('_'), 0, 0);
    static const QHash<QString, VoxelPieceKind> kinds = {
        {QStringLiteral("ceasarIcon"), VoxelPieceKind::Caesar},
        {QStringLiteral("caesarIcon"), VoxelPieceKind::Caesar},
        {QStringLiteral("generalIcon"), VoxelPieceKind::Centurion},
        {QStringLiteral("infantryIcon"), VoxelPieceKind::Legionary},
        {QStringLiteral("cavalryIcon"), VoxelPieceKind::Eques},
        {QStringLiteral("catapultIcon"), VoxelPieceKind::Onager},
        {QStringLiteral("galleyIcon"), VoxelPieceKind::Galley},
        {QStringLiteral("newCityIcon"), VoxelPieceKind::City},
        {QStringLiteral("cityIcon"), VoxelPieceKind::City},
        {QStringLiteral("walledCityIcon"), VoxelPieceKind::WalledCity},
        {QStringLiteral("wallIcon"), VoxelPieceKind::WallWorks},
        {QStringLiteral("fireCityIcon"), VoxelPieceKind::BurningCity},
        // Dialog scenes
        {QStringLiteral("coeIcon"), VoxelPieceKind::Emblem},
        {QStringLiteral("combatIcon"), VoxelPieceKind::Charge},
        {QStringLiteral("victoryIcon"), VoxelPieceKind::Victory},
        {QStringLiteral("deadIcon"), VoxelPieceKind::Fallen},
        {QStringLiteral("retreatIcon"), VoxelPieceKind::Retreat},
        {QStringLiteral("captureIcon"), VoxelPieceKind::Captive},
        {QStringLiteral("redFlag"), VoxelPieceKind::Flag},
        {QStringLiteral("greenFlag"), VoxelPieceKind::Flag},
        {QStringLiteral("blueFlag"), VoxelPieceKind::Flag},
        {QStringLiteral("yellowFlag"), VoxelPieceKind::Flag},
        {QStringLiteral("blackFlag"), VoxelPieceKind::Flag},
        {QStringLiteral("orangeFlag"), VoxelPieceKind::Flag},
    };
    auto it = kinds.constFind(base);
    if (it == kinds.constEnd()) return false;
    if (kind) *kind = it.value();
    return true;
}

namespace {

// "redFlag.png" -> 'A', and so on: the same player colors as Player::getColorForPlayer.
QChar playerForFlagPath(const QString &resourcePath)
{
    const QString base = QFileInfo(resourcePath).completeBaseName();
    static const QHash<QString, QChar> players = {
        {QStringLiteral("redFlag"), QChar('A')},    {QStringLiteral("greenFlag"), QChar('B')},
        {QStringLiteral("blueFlag"), QChar('C')},   {QStringLiteral("yellowFlag"), QChar('D')},
        {QStringLiteral("blackFlag"), QChar('E')},  {QStringLiteral("orangeFlag"), QChar('F')},
    };
    return players.value(base);
}

QChar effectivePlayer(VoxelPieceKind kind, const QString &resourcePath, QChar playerId)
{
    if (kind == VoxelPieceKind::Flag && playerId.isNull()) return playerForFlagPath(resourcePath);
    return playerId;
}

} // namespace

QPixmap VoxelIcons::pixmap(const QString &resourcePath, QChar playerId, int size)
{
    VoxelPieceKind kind;
    if (kindForPath(resourcePath, &kind)) return pixmap(kind, effectivePlayer(kind, resourcePath, playerId), size);
    return QPixmap(resourcePath);
}

QIcon VoxelIcons::icon(const QString &resourcePath, QChar playerId)
{
    VoxelPieceKind kind;
    if (kindForPath(resourcePath, &kind)) return icon(kind, effectivePlayer(kind, resourcePath, playerId));
    return QIcon(resourcePath);
}

QPixmap VoxelIcons::dialogPixmap(const QString &resourcePath, int logicalSize)
{
    const qreal dpr = qGuiApp ? qGuiApp->devicePixelRatio() : 1.0;
    const int pixels = qMax(8, qRound(logicalSize * dpr));
    VoxelPieceKind kind;
    QPixmap pm;
    if (kindForPath(resourcePath, &kind)) {
        pm = pixmap(kind, effectivePlayer(kind, resourcePath, QChar()), pixels);
    } else {
        pm = QPixmap(resourcePath).scaled(pixels, pixels, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    }
    pm.setDevicePixelRatio(dpr);
    return pm;
}
