// The headless board generator never paints pieces. GamePiece and City reference
// VoxelIcons only in their paint() methods, so this stub satisfies the linker without
// pulling in the voxel renderer.
#include "voxelicons.h"

namespace VoxelIcons {
QPixmap pixmap(const QString &, QChar, int) { return QPixmap(); }
}
