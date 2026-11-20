#ifndef VOXELPIECES_H
#define VOXELPIECES_H

#include <QVector>
#include <QVector3D>
#include <QMatrix4x4>
#include <QColor>
#include <QChar>
#include <QStringList>

/**
 * @brief Voxel game pieces, ported from LAUSinistarGame/characters.html.
 *
 * Models are sculpted from solid shapes (boxes, balls, rods, cones, gables) in
 * voxel units and sampled at every integer point. A model faces +x, +y is the
 * figure's left, z is up, and its lowest voxel rests on z = 0.
 *
 * Voxels painted with the team color store a lightness multiplier in r/g/b
 * (team == true), so one mesh serves every player: the renderer multiplies by
 * the owner's color.
 */
struct Voxel {
    int x, y, z;
    float r, g, b;   // sRGB 0-1, or a lightness multiplier when team is set
    bool glow;       // unlit: eyes, gold, lit windows, fire
    bool team;       // tinted with the owning player's color
    int bone;        // index into VoxelModel::boneNames
};

struct VoxelModel {
    QVector<Voxel> voxels;        // every filled cell (hidden ones included)
    QStringList boneNames;        // index 0 is always "body"
    QVector<QVector3D> pivots;    // pivot of each bone, in model coordinates
    int height = 0;               // highest voxel z
};

// One visible cube face: voxel index into VoxelModel::voxels, and the face's normal
// as a sign (+1/-1) along axis (0 = x, 1 = y, 2 = z).
struct VoxelFace {
    int voxel;
    int axis;
    int sign;
};

enum class VoxelPieceKind {
    Legionary,    // infantry
    Centurion,    // general
    Caesar,
    Eques,        // cavalry
    Onager,       // catapult
    Galley,
    City,
    WalledCity,
    BurningCity,
    Count
};

namespace VoxelPieces {
// Builds the model for a piece. Deterministic: the same kind always gives the same voxels.
VoxelModel build(VoxelPieceKind kind);

// The same, built once and kept (GUI thread only).
const VoxelModel &model(VoxelPieceKind kind);

// Every face with no voxel beside it, never the bottom (the camera always looks down).
QVector<VoxelFace> exposedFaces(const VoxelModel &model);

// The rest pose of each bone (index matches boneNames): the bone's pivot, lifted half a
// voxel so the bottom layer sits on the ground, with banners leaning as in a breeze.
// Bone vertices are given relative to their pivot (see VoxelModel::pivots).
QVector<QMatrix4x4> restPose(const VoxelModel &model);

// Which way a piece faces when shown: 0 faces the viewer (south), positive turns it
// toward the viewer's right.
float yawDegrees(VoxelPieceKind kind);

// The camera looks down on pieces from the south, this many degrees above the ground.
constexpr float ELEVATION_DEGREES = 40.0f;

// The color that tints a player's TEAM voxels ('A'..'F'). A null QChar gives the
// neutral imperial red of the original models.
QColor teamColor(QChar playerId);
}

#endif // VOXELPIECES_H
