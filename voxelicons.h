#ifndef VOXELICONS_H
#define VOXELICONS_H

#include <QChar>
#include <QIcon>
#include <QImage>
#include <QPixmap>
#include <QString>

#include "voxelpieces.h"

/**
 * @brief The voxel pieces as ordinary images, for menus, dialogs and 2D views.
 *
 * Pieces are drawn in software (no OpenGL context needed) from the same view as the
 * OpenGL map: seen from the south, VoxelPieces::iconElevationDegrees() above the ground,
 * lit the same way, with a thin dark outline so they read at small sizes. Each piece
 * fills a square transparent image. Results are cached; call from the GUI thread.
 *
 * playerId tints the TEAM voxels with that player's color; a null QChar gives the
 * neutral imperial red.
 */
namespace VoxelIcons {

QImage image(VoxelPieceKind kind, QChar playerId = QChar(), int size = 128);
QPixmap pixmap(VoxelPieceKind kind, QChar playerId = QChar(), int size = 128);
QIcon icon(VoxelPieceKind kind, QChar playerId = QChar());

// The piece a legacy icon path stands for (":/images/infantryIcon.png",
// ":/images/colored/cavalryIcon_red.png", ...). Returns false for other images.
bool kindForPath(const QString &resourcePath, VoxelPieceKind *kind);

// Drop-in replacements for QPixmap(path) / QIcon(path): piece icons become voxel
// renders, any other path loads the file as before.
// Dialog scenes map too (":/images/combatIcon.png", ":/images/coeIcon.png", ...), and
// a player flag (":/images/redFlag.png") takes its color from the file name unless
// playerId is given.
QPixmap pixmap(const QString &resourcePath, QChar playerId = QChar(), int size = 128);
QIcon icon(const QString &resourcePath, QChar playerId = QChar());

// For QMessageBox::setIconPixmap and dialog labels: the icon at `logicalSize` points,
// rendered at the screen's pixel density so it stays sharp on Retina displays.
QPixmap dialogPixmap(const QString &resourcePath, int logicalSize = 64);

}

#endif // VOXELICONS_H
