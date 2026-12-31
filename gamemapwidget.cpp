#include "gamemapwidget.h"
#include "voxelicons.h"
#include "voxelroads.h"
#include "player.h"
#include "building.h"
#include "gamepiece.h"
#include "playerinfowidget.h"
#include "moveenumeratorwidget.h"
#include "moveenumerator.h"

#include <QDebug>
#include <QMenu>
#include <QActionGroup>
#include <QWheelEvent>
#include <QMouseEvent>
#include <QCloseEvent>
#include <QtMath>
#include <QVector2D>
#include <QVector4D>
#include <QLineF>
#include <QFile>
#include <algorithm>
#include <QFileInfo>
#include <QFileDialog>
#include <QMessageBox>
#include <QApplication>
#include <QUrl>
#include <QSettings>
#include <QStandardPaths>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <random>
#include <limits>

// Cities are drawn this much bigger than other pieces in a territory of the same size,
// so they stand out as the hubs the roads connect.
static constexpr float CITY_SCALE = 1.6f;

// Pieces aboard a galley: their voxels this fraction of the galley's, standing this many
// galley voxels up (the top of its deck).
static constexpr float DECK_PIECE_SCALE = 0.3f;
static constexpr float DECK_HEIGHT = 6.5f;

// Players' standards on the income track: their size (map pixels) and the gap between
// standards sharing a coin. A coin is about 95 map pixels across.
static constexpr float INCOME_FLAG_SIZE = 150.0f;
static constexpr float INCOME_FLAG_GAP = 55.0f;
// A standard slides to its new coin at this speed (map pixels a second), taking between
// the min and max seconds.
static constexpr double INCOME_SLIDE_SPEED = 600.0;
static constexpr double INCOME_SLIDE_MIN = 0.5;
static constexpr double INCOME_SLIDE_MAX = 2.0;

// Pieces in a disputed territory jump about (sizes are fractions of the piece's size).
static constexpr double DISPUTE_HOP_PERIOD_MIN = 0.45;   // seconds a hop, per piece
static constexpr double DISPUTE_HOP_PERIOD_MAX = 0.8;
static constexpr double DISPUTE_HOP_HEIGHT = 0.2;   // typical; each hop 0.5x to 1.5x this
static constexpr double DISPUTE_HOP_WANDER = 0.15;  // how far a hop lands from home
static constexpr double DISPUTE_HOP_TWIST = 30.0;   // degrees a hop may turn either way

// Helper function to load shader source from resource file
static QString loadShaderSource(const QString &resourcePath)
{
    QFile file(resourcePath);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        qWarning() << "Failed to open shader file:" << resourcePath;
        return QString();
    }
    return QString::fromUtf8(file.readAll());
}

GameMapWidget::GameMapWidget(QWidget *parent)
    : QOpenGLWidget(parent)
    , m_vbo(QOpenGLBuffer::VertexBuffer)
    , m_iconVbo(QOpenGLBuffer::VertexBuffer)
{
    // Create the map graph (loads from CSV in constructor)
    m_graph = new MapGraph();

    // Set minimum size
    setMinimumSize(800, 600);

    // Enable mouse tracking for hover detection
    setMouseTracking(true);

    // Setup momentum timer (60 FPS)
    m_momentumTimer.setInterval(16);
    connect(&m_momentumTimer, &QTimer::timeout, this, &GameMapWidget::onMomentumTick);

    // Debris from destroyed pieces (60 FPS while any is in flight or on the ground)
    m_debrisTimer.setInterval(16);
    connect(&m_debrisTimer, &QTimer::timeout, this, &GameMapWidget::onDebrisTick);
    m_moveTimer.setInterval(16);
    connect(&m_moveTimer, &QTimer::timeout, this, [this]() { update(); });
    m_moveClock.start();

    // Setup camera animation (used for combat zoom in/out and pans between territories)
    m_viewAnimation = new QVariantAnimation(this);
    m_viewAnimation->setStartValue(0.0);
    m_viewAnimation->setEndValue(1.0);
    m_viewAnimation->setEasingCurve(QEasingCurve::InOutCubic);
    connect(m_viewAnimation, &QVariantAnimation::valueChanged, this, [this](const QVariant &value) {
        float t = value.toFloat();
        QPointF center = m_animStartCenter + (m_animEndCenter - m_animStartCenter) * t;
        float logZoom = (1.0f - t) * qLn(m_animStartZoom) + t * qLn(m_animEndZoom)
                        - m_animZoomDip * qSin(static_cast<float>(M_PI) * t);
        applyView(center, qExp(logZoom));
    });

    // Setup click sound
    m_clickSound = new QSoundEffect(this);
    m_clickSound->setSource(QUrl("qrc:/images/click.wav"));
    m_clickSound->setVolume(0.3f);  // Faint volume for all clicks
    m_clickTimer.start();  // Start timer for throttling clicks

    // Create menu bar
    createMenuBar();
}

GameMapWidget::~GameMapWidget()
{
    makeCurrent();

    m_voxelRenderer.cleanup();
    delete m_shaderProgram;
    delete m_screenShader;
    delete m_iconShader;
    delete m_lineShader;
    delete m_mapTexture;
    delete m_indexTexture;
    delete m_ownershipTexture;
    delete m_cityIconTexture;
    delete m_fortifiedCityIconTexture;
    delete m_burningCityIconTexture;
    for (int p = 0; p < NUM_PLAYER_COLORS; ++p) {
        delete m_galleyIconTextures[p];
    }
    for (int u = 0; u < NUM_UNIT_TYPES; ++u) {
        for (int p = 0; p < NUM_PLAYER_COLORS; ++p) {
            delete m_unitIconTextures[u][p];
        }
    }
    delete m_fbo;
    m_vbo.destroy();
    m_vao.destroy();
    m_iconVbo.destroy();
    m_iconVao.destroy();

    doneCurrent();

    delete m_graph;
}

void GameMapWidget::createMenuBar()
{
    m_menuBar = new QMenuBar(this);

    // Style menu bar for better visibility
    m_menuBar->setStyleSheet(
        "QMenuBar { background-color: white; color: black; }"
        "QMenuBar::item { background-color: white; color: black; }"
        "QMenuBar::item:selected { background-color: lightblue; }"
        "QMenu { background-color: white; color: black; }"
        "QMenu::item:selected { background-color: lightblue; }"
    );

    QMenu *fileMenu = m_menuBar->addMenu("&File");

    QAction *saveAction = fileMenu->addAction(
        QApplication::style()->standardIcon(QStyle::SP_DialogSaveButton),
        "&Save Game",
        this,
        &GameMapWidget::saveGame,
        QKeySequence::Save
    );

    QAction *loadAction = fileMenu->addAction(
        QApplication::style()->standardIcon(QStyle::SP_DirOpenIcon),
        "&Load Game",
        this,
        &GameMapWidget::loadGame,
        QKeySequence::Open
    );

    fileMenu->addSeparator();

    QAction *exitAction = fileMenu->addAction(
        QApplication::style()->standardIcon(QStyle::SP_DialogCloseButton),
        "E&xit",
        this,
        &QWidget::close,
        QKeySequence::Quit
    );

    // View menu
    QMenu *viewMenu = m_menuBar->addMenu("&View");
    QAction *showPlayerViewerAction = viewMenu->addAction(
        "Show &Player Viewer",
        this,
        [this]() {
            if (m_playerInfoWidget) {
                m_playerInfoWidget->show();
                m_playerInfoWidget->raise();
                m_playerInfoWidget->activateWindow();
            }
        }
    );

    QAction *showMoveEnumeratorAction = viewMenu->addAction(
        "Show &Move Enumerator",
        this,
        [this]() {
            qDebug() << "Move Enumerator menu item clicked";
            if (!m_moveEnumeratorWidget) {
                qDebug() << "Creating new MoveEnumeratorWidget";
                m_moveEnumeratorWidget = new MoveEnumeratorWidget(nullptr);
            }
            qDebug() << "Setting game state with" << m_players.size() << "players";
            m_moveEnumeratorWidget->setGameState(m_players, m_graph);
            m_moveEnumeratorWidget->show();
            m_moveEnumeratorWidget->raise();
            m_moveEnumeratorWidget->activateWindow();
            qDebug() << "Widget should be visible now";
        }
    );

    viewMenu->addSeparator();

    // Toggle between the 3D voxel pieces and the flat icons
    QAction *voxelPiecesAction = viewMenu->addAction("3D &Voxel Pieces");
    voxelPiecesAction->setCheckable(true);
    voxelPiecesAction->setChecked(m_voxelPiecesEnabled);
    connect(voxelPiecesAction, &QAction::toggled, this, [this](bool checked) {
        m_voxelPiecesEnabled = checked;
        update();
    });

    viewMenu->addSeparator();

    // Heat map visualization submenu
    QMenu *heatMapMenu = viewMenu->addMenu("&Heat Map");

    // Create action group for radio button behavior
    m_heatMapActionGroup = new QActionGroup(this);
    m_heatMapActionGroup->setExclusive(true);

    QAction *heatMapNone = heatMapMenu->addAction("&None (Ownership Only)");
    heatMapNone->setCheckable(true);
    heatMapNone->setChecked(true);
    heatMapNone->setData(static_cast<int>(HeatMapMode::None));
    m_heatMapActionGroup->addAction(heatMapNone);

    // PlayerReachability removed - replaced by MaxForceProjection which uses MoveEnumerator

    QAction *heatMapForce = heatMapMenu->addAction("Max &Force Projection (1 Turn)");
    heatMapForce->setCheckable(true);
    heatMapForce->setData(static_cast<int>(HeatMapMode::MaxForceProjection));
    m_heatMapActionGroup->addAction(heatMapForce);

    QAction *heatMapForce2 = heatMapMenu->addAction("Max Force Projection (&2 Turn)");
    heatMapForce2->setCheckable(true);
    heatMapForce2->setData(static_cast<int>(HeatMapMode::MaxForceProjectionTwoTurn));
    m_heatMapActionGroup->addAction(heatMapForce2);

    QAction *heatMapThreat = heatMapMenu->addAction("&Enemy Threat (1 Turn)");
    heatMapThreat->setCheckable(true);
    heatMapThreat->setData(static_cast<int>(HeatMapMode::EnemyThreat));
    m_heatMapActionGroup->addAction(heatMapThreat);

    QAction *heatMapThreat2 = heatMapMenu->addAction("Enemy Threat (&2 Turn)");
    heatMapThreat2->setCheckable(true);
    heatMapThreat2->setData(static_cast<int>(HeatMapMode::EnemyThreatTwoTurn));
    m_heatMapActionGroup->addAction(heatMapThreat2);

    QAction *heatMapRisk = heatMapMenu->addAction("Risk &Level");
    heatMapRisk->setCheckable(true);
    heatMapRisk->setData(static_cast<int>(HeatMapMode::RiskLevel));
    m_heatMapActionGroup->addAction(heatMapRisk);

    // Connect action group to slot
    connect(m_heatMapActionGroup, &QActionGroup::triggered, this, [this](QAction *action) {
        HeatMapMode mode = static_cast<HeatMapMode>(action->data().toInt());
        setHeatMapMode(mode);
    });

    QMenu *helpMenu = m_menuBar->addMenu("&Help");
    QAction *aboutAction = helpMenu->addAction(
        QApplication::style()->standardIcon(QStyle::SP_MessageBoxInformation),
        "&About",
        this,
        &GameMapWidget::showAbout
    );
}

void GameMapWidget::initializeGL()
{
    initializeOpenGLFunctions();

    qDebug() << "OpenGL version:" << reinterpret_cast<const char*>(glGetString(GL_VERSION));

    // Dark gray background for letterbox areas
    glClearColor(0.2f, 0.2f, 0.2f, 1.0f);

    // Initialize window pixel size
    m_windowPixelSize = QSize(width() * devicePixelRatio(), height() * devicePixelRatio());

    createShaders();
    createGeometry();
    loadTextures();
    createOwnershipTexture();
    createIconResources();
    m_voxelRenderer.initialize();
    createFramebuffer();
    updateMvpMatrix();

    // Update ownership now that OpenGL resources are ready
    // (setPlayers may have been called before initializeGL)
    updateTerritoryOwnership();
}

void GameMapWidget::createShaders()
{
    // Create map processing shader (renders to FBO)
    m_shaderProgram = new QOpenGLShaderProgram(this);

    QString mapVertSource = loadShaderSource(":/shaders/shaders/map.vert");
    QString mapFragSource = loadShaderSource(":/shaders/shaders/map.frag");

    if (mapVertSource.isEmpty() || mapFragSource.isEmpty()) {
        qWarning() << "Failed to load map shader source files";
        return;
    }

    if (!m_shaderProgram->addShaderFromSourceCode(QOpenGLShader::Vertex, mapVertSource)) {
        qWarning() << "Vertex shader compilation failed:" << m_shaderProgram->log();
        return;
    }

    if (!m_shaderProgram->addShaderFromSourceCode(QOpenGLShader::Fragment, mapFragSource)) {
        qWarning() << "Fragment shader compilation failed:" << m_shaderProgram->log();
        return;
    }

    if (!m_shaderProgram->link()) {
        qWarning() << "Shader linking failed:" << m_shaderProgram->log();
        return;
    }

    qDebug() << "Map shader compiled and linked successfully";

    // Create screen shader (renders FBO texture to screen)
    m_screenShader = new QOpenGLShaderProgram(this);

    QString screenVertSource = loadShaderSource(":/shaders/shaders/screen.vert");
    QString screenFragSource = loadShaderSource(":/shaders/shaders/screen.frag");

    if (screenVertSource.isEmpty() || screenFragSource.isEmpty()) {
        qWarning() << "Failed to load screen shader source files";
        return;
    }

    if (!m_screenShader->addShaderFromSourceCode(QOpenGLShader::Vertex, screenVertSource)) {
        qWarning() << "Screen vertex shader compilation failed:" << m_screenShader->log();
        return;
    }

    if (!m_screenShader->addShaderFromSourceCode(QOpenGLShader::Fragment, screenFragSource)) {
        qWarning() << "Screen fragment shader compilation failed:" << m_screenShader->log();
        return;
    }

    if (!m_screenShader->link()) {
        qWarning() << "Screen shader linking failed:" << m_screenShader->log();
        return;
    }

    qDebug() << "Screen shader compiled and linked successfully";
}

void GameMapWidget::createGeometry()
{
    // Quad vertices: position (x, y) and texCoord (u, v)
    float vertices[] = {
        // Position      // TexCoord
        -1.0f,  1.0f,    0.0f, 0.0f,   // Top-left
         1.0f,  1.0f,    1.0f, 0.0f,   // Top-right
         1.0f, -1.0f,    1.0f, 1.0f,   // Bottom-right
        -1.0f, -1.0f,    0.0f, 1.0f,   // Bottom-left
    };

    m_vao.create();
    m_vao.bind();

    m_vbo.create();
    m_vbo.bind();
    m_vbo.allocate(vertices, sizeof(vertices));

    // Position attribute (location 0)
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), nullptr);

    // TexCoord attribute (location 1)
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                          reinterpret_cast<void*>(2 * sizeof(float)));

    m_vbo.release();
    m_vao.release();

    qDebug() << "Geometry created";
}

void GameMapWidget::loadTextures()
{
    // Load map image from resources
    QImage mapImage(":/images/Map.jpg");
    if (mapImage.isNull()) {
        qWarning() << "Failed to load map image from resources";
        return;
    }

    m_mapSize = mapImage.size();
    qDebug() << "Map loaded:" << m_mapSize.width() << "x" << m_mapSize.height();

    // Create map texture with linear filtering
    m_mapTexture = new QOpenGLTexture(mapImage);
    m_mapTexture->setMinificationFilter(QOpenGLTexture::LinearMipMapLinear);
    m_mapTexture->setMagnificationFilter(QOpenGLTexture::Linear);
    m_mapTexture->setWrapMode(QOpenGLTexture::ClampToEdge);
    qDebug() << "Map texture created";

    // Load territory index image
    m_indexImage = QImage(":/images/territories_index.png");
    if (m_indexImage.isNull()) {
        qWarning() << "Failed to load territory index image from resources";
        return;
    }

    // Convert to grayscale format for consistent pixel access
    m_indexImage = m_indexImage.convertToFormat(QImage::Format_Grayscale8);
    qDebug() << "Territory index loaded:" << m_indexImage.width() << "x" << m_indexImage.height();

    // The black city dots printed on the map, which roads start and end at.
    QFile anchors(":/images/city_anchors.csv");
    if (anchors.open(QIODevice::ReadOnly | QIODevice::Text)) {
        anchors.readLine();   // header: ID,Name,X,Y
        while (!anchors.atEnd()) {
            const QStringList f = QString::fromUtf8(anchors.readLine()).trimmed().split(QLatin1Char(','));
            if (f.size() >= 4) m_cityAnchors.insert(f[0].toInt(), QPointF(f[2].toDouble(), f[3].toDouble()));
        }
    } else {
        qWarning() << "Failed to open city_anchors.csv from resources";
    }

    // The coins of the income track along the bottom of the map (10 to 260 in fives).
    QFile track(":/images/income_track.csv");
    if (track.open(QIODevice::ReadOnly | QIODevice::Text)) {
        track.readLine();   // header: Value,X,Y
        while (!track.atEnd()) {
            const QStringList f = QString::fromUtf8(track.readLine()).trimmed().split(QLatin1Char(','));
            if (f.size() >= 3) m_incomeTrack.insert(f[0].toInt(), QPointF(f[1].toDouble(), f[2].toDouble()));
        }
    } else {
        qWarning() << "Failed to open income_track.csv from resources";
    }

    // Create index texture with NEAREST filtering (no interpolation!)
    m_indexTexture = new QOpenGLTexture(m_indexImage);
    m_indexTexture->setMinificationFilter(QOpenGLTexture::Nearest);
    m_indexTexture->setMagnificationFilter(QOpenGLTexture::Nearest);
    m_indexTexture->setWrapMode(QOpenGLTexture::ClampToEdge);
    qDebug() << "Territory index texture created";
}

void GameMapWidget::createFramebuffer()
{
    // Delete existing FBO if any
    delete m_fbo;
    m_fbo = nullptr;

    if (m_mapSize.isEmpty()) {
        qWarning() << "Cannot create framebuffer: map size not set";
        return;
    }

    // Create FBO at map texture resolution for full-quality processing
    QOpenGLFramebufferObjectFormat format;
    format.setMipmap(false);
    format.setInternalTextureFormat(GL_RGBA8);

    m_fbo = new QOpenGLFramebufferObject(m_mapSize, format);

    if (!m_fbo->isValid()) {
        qWarning() << "Failed to create framebuffer object";
        delete m_fbo;
        m_fbo = nullptr;
        return;
    }

    qDebug() << "Framebuffer created:" << m_mapSize.width() << "x" << m_mapSize.height();
}

void GameMapWidget::createOwnershipTexture()
{
    // Create 60 rows x 8 columns RGB image for ownership/heat map lookup
    // Row = territory ID (1-60 maps to rows 0-59)
    // Column 0 = border color (ownership), Columns 1-4 = heat map modes
    m_ownershipImage = QImage(LUT_WIDTH, LUT_HEIGHT, QImage::Format_RGB888);
    m_ownershipImage.fill(Qt::black);  // Initialize all to black (unowned)

    // Create the texture with NEAREST filtering (no interpolation)
    m_ownershipTexture = new QOpenGLTexture(QOpenGLTexture::Target2D);
    m_ownershipTexture->setSize(LUT_WIDTH, LUT_HEIGHT);
    m_ownershipTexture->setFormat(QOpenGLTexture::RGB8_UNorm);
    m_ownershipTexture->allocateStorage();
    m_ownershipTexture->setData(QOpenGLTexture::RGB, QOpenGLTexture::UInt8, m_ownershipImage.constBits());
    m_ownershipTexture->setMinificationFilter(QOpenGLTexture::Nearest);
    m_ownershipTexture->setMagnificationFilter(QOpenGLTexture::Nearest);
    m_ownershipTexture->setWrapMode(QOpenGLTexture::ClampToEdge);

    qDebug() << "Ownership texture created:" << LUT_WIDTH << "x" << LUT_HEIGHT << "RGB";
}

void GameMapWidget::updateTerritoryOwnership()
{
    if (!m_ownershipTexture || m_ownershipImage.isNull()) {
        return;
    }

    // Make OpenGL context current
    makeCurrent();

    // Clear only column 0 (ownership) to black, not the entire image
    // This preserves heat map data in other columns
    for (int row = 0; row < LUT_HEIGHT; row++) {
        m_ownershipImage.setPixelColor(0, row, Qt::black);
    }

    // Update ownership colors based on player territories
    for (Player *player : m_players) {
        QColor playerColor = getPlayerColor(player->getId());

        // Darken the color if it's not this player's turn
        if (!player->isMyTurn()) {
            // Make it darker (multiply RGB by 0.65 for a dimmed effect)
            playerColor = QColor(
                static_cast<int>(playerColor.red() * 0.65),
                static_cast<int>(playerColor.green() * 0.65),
                static_cast<int>(playerColor.blue() * 0.65)
            );
        }

        const QList<QString> &territories = player->getOwnedTerritories();

        for (const QString &territoryName : territories) {
            Territory territory = m_graph->getTerritory(territoryName);
            if (territory.id > 0 && territory.id <= 60) {
                // Row = territory ID - 1 (0-indexed), Column 0
                int row = territory.id - 1;
                m_ownershipImage.setPixelColor(0, row, playerColor);
            }
        }
    }

    // Upload updated image to texture
    m_ownershipTexture->setData(QOpenGLTexture::RGB, QOpenGLTexture::UInt8, m_ownershipImage.constBits());

    doneCurrent();

    // Refresh heat map data since troop positions may have changed
    updateHeatMap();

    // Trigger repaint
    update();
}

void GameMapWidget::setHeatMapMode(HeatMapMode mode)
{
    if (m_heatMapMode == mode) {
        return;
    }

    m_heatMapMode = mode;
    qDebug() << "Heat map mode changed to:" << static_cast<int>(mode);

    // Update the heat map data for the new mode
    if (mode != HeatMapMode::None) {
        updateHeatMap();
    }

    // Trigger repaint
    update();
}

void GameMapWidget::updateHeatMap()
{
    if (!m_ownershipTexture || m_ownershipImage.isNull()) {
        return;
    }

    if (m_heatMapMode == HeatMapMode::None) {
        return;  // Nothing to update
    }

    // Call the appropriate helper based on mode
    switch (m_heatMapMode) {
        case HeatMapMode::PlayerReachability:
            // Deprecated - fall through to MaxForceProjection
        case HeatMapMode::MaxForceProjection:
            updateHeatMapMaxForce();
            break;
        case HeatMapMode::MaxForceProjectionTwoTurn:
            updateHeatMapMaxForceTwoTurn();
            break;
        case HeatMapMode::EnemyThreat:
            updateHeatMapEnemyThreat();
            break;
        case HeatMapMode::EnemyThreatTwoTurn:
            updateHeatMapEnemyThreatTwoTurn();
            break;
        case HeatMapMode::RiskLevel:
            updateHeatMapRiskLevel();
            break;
        default:
            break;
    }
}

void GameMapWidget::updateHeatMapMaxForce()
{
    if (m_players.isEmpty() || m_currentPlayerIndex < 0 || m_currentPlayerIndex >= m_players.size()) {
        return;
    }

    Player *currentPlayer = m_players[m_currentPlayerIndex];
    if (!currentPlayer) return;

    makeCurrent();

    // Clear column 2 (max force) to black
    for (int row = 0; row < LUT_HEIGHT; row++) {
        m_ownershipImage.setPixelColor(2, row, Qt::black);
    }

    // Use MoveEnumerator to get accurate reachability
    MoveEnumerator enumerator;
    TurnMoveEnumeration enumeration = enumerator.enumerateAllMoves(currentPlayer, m_players, m_graph);

    // Get the reachability breakdown (includes troops on galleys)
    QMap<QString, ReachabilityBreakdown> breakdown = enumeration.getReachabilityBreakdown();

    // Convert to simple force map
    QMap<QString, int> maxForceMap;
    for (auto it = breakdown.constBegin(); it != breakdown.constEnd(); ++it) {
        maxForceMap[it.key()] = it.value().total();
    }

    qDebug() << "Force projection (MoveEnumerator): maxForceMap has" << maxForceMap.size() << "territories";

    // Find max force for color scaling
    int maxForce = 1;
    for (int force : maxForceMap) {
        maxForce = qMax(maxForce, force);
    }

    // Color territories based on reachability
    // - Owned but unreachable territories: RED (vulnerable)
    // - Reachable territories: Blue->Yellow->Green gradient based on force
    // - Unowned and unreachable: no color (black)

    // First, mark owned territories that are unreachable as red
    const QList<QString> &ownedTerritories = currentPlayer->getOwnedTerritories();
    for (const QString &territoryName : ownedTerritories) {
        Territory territory = m_graph->getTerritory(territoryName);
        if (territory.id <= 0 || territory.id > 60) continue;

        int force = maxForceMap.value(territoryName, 0);
        if (force == 0) {
            // Owned but no troops can reach - mark as red (vulnerable)
            int row = territory.id - 1;
            m_ownershipImage.setPixelColor(2, row, QColor(255, 0, 0));
        }
    }

    // Then color reachable territories with force gradient
    for (auto it = maxForceMap.constBegin(); it != maxForceMap.constEnd(); ++it) {
        const QString &territoryName = it.key();
        int force = it.value();

        if (force == 0) continue;  // Skip territories with no troops reachable

        Territory territory = m_graph->getTerritory(territoryName);
        if (territory.id <= 0 || territory.id > 60) continue;

        int row = territory.id - 1;

        // Scale force to color: Blue (low) -> Yellow (medium) -> Green (high)
        float ratio = static_cast<float>(force) / maxForce;

        int r, g, b;
        if (ratio < 0.5f) {
            // Blue to Yellow
            float t = ratio * 2.0f;
            r = static_cast<int>(t * 255);
            g = static_cast<int>(t * 255);
            b = static_cast<int>((1.0f - t) * 255);
        } else {
            // Yellow to Green
            float t = (ratio - 0.5f) * 2.0f;
            r = static_cast<int>((1.0f - t) * 255);
            g = 255;
            b = 0;
        }

        m_ownershipImage.setPixelColor(2, row, QColor(r, g, b));
    }

    // Upload to texture
    m_ownershipTexture->setData(QOpenGLTexture::RGB, QOpenGLTexture::UInt8, m_ownershipImage.constBits());
    doneCurrent();

    qDebug() << "Updated max force heat map (MoveEnumerator), max force:" << maxForce;
}

void GameMapWidget::updateHeatMapMaxForceTwoTurn()
{
    if (m_players.isEmpty() || m_currentPlayerIndex < 0 || m_currentPlayerIndex >= m_players.size()) {
        return;
    }

    Player *currentPlayer = m_players[m_currentPlayerIndex];
    if (!currentPlayer) return;

    makeCurrent();

    // Clear column 6 (max force 2-turn) to black
    for (int row = 0; row < LUT_HEIGHT; row++) {
        m_ownershipImage.setPixelColor(6, row, Qt::black);
    }

    // Use 4-slot MoveEnumerator for 2-turn projection
    // Slots 1-2: Use current moves remaining (reduces as player moves)
    // Slots 3-4: Full moves for next turn
    MoveEnumerator enumerator;
    TwoTurnMoveEnumeration enumeration = enumerator.enumerateAllMoves2Turn(currentPlayer, m_players, m_graph);

    // Get the reachability breakdown (includes troops on galleys)
    QMap<QString, ReachabilityBreakdown> breakdown = enumeration.getReachabilityBreakdown();

    // Convert to simple force map
    QMap<QString, int> maxForceMap;
    for (auto it = breakdown.constBegin(); it != breakdown.constEnd(); ++it) {
        maxForceMap[it.key()] = it.value().total();
    }

    qDebug() << "Force projection (2-turn): territories:" << maxForceMap.size()
             << ", general moves:" << enumeration.totalGeneralMoveCount()
             << ", troop moves:" << enumeration.totalTroopMoveCount()
             << ", cavalry moves:" << enumeration.totalCavalryMoveCount();

    // Find max force for color scaling
    int maxForce = 1;
    for (int force : maxForceMap) {
        maxForce = qMax(maxForce, force);
    }

    // Color territories based on reachability
    // - Owned but unreachable territories: RED (vulnerable)
    // - Reachable territories: Blue->Yellow->Green gradient based on force
    // - Unowned and unreachable: no color (black)

    // First, mark owned territories that are unreachable as red
    const QList<QString> &ownedTerritories = currentPlayer->getOwnedTerritories();
    for (const QString &territoryName : ownedTerritories) {
        Territory territory = m_graph->getTerritory(territoryName);
        if (territory.id <= 0 || territory.id > 60) continue;

        int force = maxForceMap.value(territoryName, 0);
        if (force == 0) {
            // Owned but no troops can reach - mark as red (vulnerable)
            int row = territory.id - 1;
            m_ownershipImage.setPixelColor(6, row, QColor(255, 0, 0));
        }
    }

    // Then color reachable territories with force gradient
    for (auto it = maxForceMap.constBegin(); it != maxForceMap.constEnd(); ++it) {
        const QString &territoryName = it.key();
        int force = it.value();

        if (force == 0) continue;  // Skip territories with no troops reachable

        Territory territory = m_graph->getTerritory(territoryName);
        if (territory.id <= 0 || territory.id > 60) continue;

        int row = territory.id - 1;

        // Scale force to color: Blue (low) -> Yellow (medium) -> Green (high)
        float ratio = static_cast<float>(force) / maxForce;

        int r, g, b;
        if (ratio < 0.5f) {
            // Blue to Yellow
            float t = ratio * 2.0f;
            r = static_cast<int>(t * 255);
            g = static_cast<int>(t * 255);
            b = static_cast<int>((1.0f - t) * 255);
        } else {
            // Yellow to Green
            float t = (ratio - 0.5f) * 2.0f;
            r = static_cast<int>((1.0f - t) * 255);
            g = 255;
            b = 0;
        }

        m_ownershipImage.setPixelColor(6, row, QColor(r, g, b));
    }

    // Upload to texture
    m_ownershipTexture->setData(QOpenGLTexture::RGB, QOpenGLTexture::UInt8, m_ownershipImage.constBits());
    doneCurrent();

    qDebug() << "Updated max force (2-turn) heat map, max force:" << maxForce;
}

void GameMapWidget::updateHeatMapEnemyThreat()
{
    if (m_players.isEmpty() || m_currentPlayerIndex < 0 || m_currentPlayerIndex >= m_players.size()) {
        return;
    }

    Player *currentPlayer = m_players[m_currentPlayerIndex];
    if (!currentPlayer) return;

    makeCurrent();

    // Clear column 3 (enemy threat) to black
    for (int row = 0; row < LUT_HEIGHT; row++) {
        m_ownershipImage.setPixelColor(3, row, Qt::black);
    }

    // Calculate enemy threat using MoveEnumerator for accurate force projection
    MoveEnumerator enumerator;
    QMap<QString, int> enemyThreat;  // territory -> max enemy force that can reach
    int maxThreat = 1;

    for (Player *player : m_players) {
        if (player == currentPlayer) continue;  // Skip self

        // Use MoveEnumerator to get accurate max force projection for this enemy
        // Note: For enemies, we assume full moves (it's their turn next)
        TurnMoveEnumeration enumeration = enumerator.enumerateAllMoves(player, m_players, m_graph);
        QMap<QString, int> playerThreat = enumeration.getMaxReachabilityMap();

        // Get sea zone troop projection for enemy
        QMap<QString, int> seaZoneProjection = enumeration.getSeaZoneTroopProjection();
        for (auto it = seaZoneProjection.constBegin(); it != seaZoneProjection.constEnd(); ++it) {
            const QString &territoryName = it.key();
            if (m_graph->isSeaTerritory(territoryName)) {
                playerThreat[territoryName] = qMax(playerThreat.value(territoryName, 0), it.value());
            }
        }

        // Merge into combined enemy threat (take max from any enemy)
        for (auto it = playerThreat.constBegin(); it != playerThreat.constEnd(); ++it) {
            const QString &territoryName = it.key();
            int force = it.value();
            enemyThreat[territoryName] = qMax(enemyThreat.value(territoryName, 0), force);
            maxThreat = qMax(maxThreat, force);
        }
    }

    qDebug() << "Enemy threat (1-turn): territories:" << enemyThreat.size() << ", max threat:" << maxThreat;

    // Color territories by enemy threat - green (safe) -> yellow (mid) -> red (high)
    // Only color territories where there is actual threat
    // Include sea territories for naval threat assessment
    QList<QString> allTerritories = m_graph->getTerritoryNames();
    for (const QString &territoryName : allTerritories) {
        Territory territory = m_graph->getTerritory(territoryName);
        if (territory.id <= 0 || territory.id > 60) continue;

        int row = territory.id - 1;
        int threat = enemyThreat.value(territoryName, 0);

        if (threat == 0) {
            // No enemy threat - leave uncolored (black)
            continue;
        }

        // Scale threat to color: Blue (low) -> Yellow (medium) -> Green (high)
        float ratio = static_cast<float>(threat) / maxThreat;

        int r, g, b;
        if (ratio < 0.5f) {
            // Blue to Yellow
            float t = ratio * 2.0f;
            r = static_cast<int>(t * 255);
            g = static_cast<int>(t * 255);
            b = static_cast<int>((1.0f - t) * 255);
        } else {
            // Yellow to Green
            float t = (ratio - 0.5f) * 2.0f;
            r = static_cast<int>((1.0f - t) * 255);
            g = 255;
            b = 0;
        }

        m_ownershipImage.setPixelColor(3, row, QColor(r, g, b));
    }

    // Upload to texture
    m_ownershipTexture->setData(QOpenGLTexture::RGB, QOpenGLTexture::UInt8, m_ownershipImage.constBits());
    doneCurrent();

    qDebug() << "Updated enemy threat heat map, max threat:" << maxThreat;
}

void GameMapWidget::updateHeatMapEnemyThreatTwoTurn()
{
    if (m_players.isEmpty() || m_currentPlayerIndex < 0 || m_currentPlayerIndex >= m_players.size()) {
        return;
    }

    Player *currentPlayer = m_players[m_currentPlayerIndex];
    if (!currentPlayer) return;

    makeCurrent();

    // Clear column 4 (two-turn enemy threat) to black - matches enum value
    for (int row = 0; row < LUT_HEIGHT; row++) {
        m_ownershipImage.setPixelColor(4, row, Qt::black);
    }

    // Calculate enemy threat using MoveEnumerator for accurate 2-turn force projection
    MoveEnumerator enumerator;
    QMap<QString, int> enemyThreat;  // territory -> max enemy force that can reach in 2 turns
    int maxThreat = 1;

    for (Player *player : m_players) {
        if (player == currentPlayer) continue;  // Skip self

        // Use 2-turn MoveEnumerator for accurate force projection
        // For enemies, we assume full moves for both turns
        TwoTurnMoveEnumeration enumeration = enumerator.enumerateAllMoves2Turn(player, m_players, m_graph);
        QMap<QString, int> playerThreat = enumeration.getMaxReachabilityMap();

        // Get sea zone troop projection for enemy
        QMap<QString, int> seaZoneProjection = enumeration.getSeaZoneTroopProjection();
        for (auto it = seaZoneProjection.constBegin(); it != seaZoneProjection.constEnd(); ++it) {
            const QString &territoryName = it.key();
            if (m_graph->isSeaTerritory(territoryName)) {
                playerThreat[territoryName] = qMax(playerThreat.value(territoryName, 0), it.value());
            }
        }

        // Merge into combined enemy threat (take max from any enemy)
        for (auto it = playerThreat.constBegin(); it != playerThreat.constEnd(); ++it) {
            const QString &territoryName = it.key();
            int force = it.value();
            enemyThreat[territoryName] = qMax(enemyThreat.value(territoryName, 0), force);
            maxThreat = qMax(maxThreat, force);
        }
    }

    qDebug() << "Enemy threat (2-turn): territories:" << enemyThreat.size() << ", max threat:" << maxThreat;

    // Color territories by enemy threat - green (low) -> yellow (mid) -> red (high)
    // Only color territories where there is actual threat
    // Include sea territories for naval threat assessment
    QList<QString> allTerritories = m_graph->getTerritoryNames();
    for (const QString &territoryName : allTerritories) {
        Territory territory = m_graph->getTerritory(territoryName);
        if (territory.id <= 0 || territory.id > 60) continue;

        int row = territory.id - 1;
        int threat = enemyThreat.value(territoryName, 0);

        if (threat == 0) {
            // No enemy threat - leave uncolored (black)
            continue;
        }

        // Scale threat to color: Blue (low) -> Yellow (medium) -> Green (high)
        float ratio = static_cast<float>(threat) / maxThreat;

        int r, g, b;
        if (ratio < 0.5f) {
            // Blue to Yellow
            float t = ratio * 2.0f;
            r = static_cast<int>(t * 255);
            g = static_cast<int>(t * 255);
            b = static_cast<int>((1.0f - t) * 255);
        } else {
            // Yellow to Green
            float t = (ratio - 0.5f) * 2.0f;
            r = static_cast<int>((1.0f - t) * 255);
            g = 255;
            b = 0;
        }

        m_ownershipImage.setPixelColor(4, row, QColor(r, g, b));
    }

    // Upload to texture
    m_ownershipTexture->setData(QOpenGLTexture::RGB, QOpenGLTexture::UInt8, m_ownershipImage.constBits());
    doneCurrent();

    qDebug() << "Updated 2-turn enemy threat heat map, max threat:" << maxThreat;
}

void GameMapWidget::updateHeatMapRiskLevel()
{
    if (m_players.isEmpty() || m_currentPlayerIndex < 0 || m_currentPlayerIndex >= m_players.size()) {
        return;
    }

    Player *currentPlayer = m_players[m_currentPlayerIndex];
    if (!currentPlayer) return;

    makeCurrent();

    // Clear column 5 (risk level) to black - matches enum value
    for (int row = 0; row < LUT_HEIGHT; row++) {
        m_ownershipImage.setPixelColor(5, row, Qt::black);
    }

    // Use MoveEnumerator for accurate force projection
    MoveEnumerator enumerator;

    // Get our force projections (1-turn and 2-turn)
    TurnMoveEnumeration our1Turn = enumerator.enumerateAllMoves(currentPlayer, m_players, m_graph);
    TwoTurnMoveEnumeration our2Turn = enumerator.enumerateAllMoves2Turn(currentPlayer, m_players, m_graph);
    QMap<QString, int> our1TurnMap = our1Turn.getMaxReachabilityMap();
    QMap<QString, int> our2TurnMap = our2Turn.getMaxReachabilityMap();

    // Add sea zone troop projections for our forces
    QMap<QString, int> ourSea1Turn = our1Turn.getSeaZoneTroopProjection();
    QMap<QString, int> ourSea2Turn = our2Turn.getSeaZoneTroopProjection();
    for (auto it = ourSea1Turn.constBegin(); it != ourSea1Turn.constEnd(); ++it) {
        if (m_graph->isSeaTerritory(it.key())) {
            our1TurnMap[it.key()] = qMax(our1TurnMap.value(it.key(), 0), it.value());
        }
    }
    for (auto it = ourSea2Turn.constBegin(); it != ourSea2Turn.constEnd(); ++it) {
        if (m_graph->isSeaTerritory(it.key())) {
            our2TurnMap[it.key()] = qMax(our2TurnMap.value(it.key(), 0), it.value());
        }
    }

    // Calculate our effective force strength: max(1-turn, 0.5 * 2-turn)
    QMap<QString, float> ourStrength;
    QSet<QString> allTerritories;
    for (auto it = our1TurnMap.constBegin(); it != our1TurnMap.constEnd(); ++it) {
        allTerritories.insert(it.key());
    }
    for (auto it = our2TurnMap.constBegin(); it != our2TurnMap.constEnd(); ++it) {
        allTerritories.insert(it.key());
    }
    for (const QString &t : allTerritories) {
        float oneTurn = static_cast<float>(our1TurnMap.value(t, 0));
        float twoTurn = static_cast<float>(our2TurnMap.value(t, 0)) * 0.5f;
        ourStrength[t] = qMax(oneTurn, twoTurn);
    }

    // Get enemy force projections (1-turn and 2-turn, combined from all enemies)
    QMap<QString, int> enemy1TurnMap;
    QMap<QString, int> enemy2TurnMap;
    for (Player *player : m_players) {
        if (player == currentPlayer) continue;

        TurnMoveEnumeration enemy1Turn = enumerator.enumerateAllMoves(player, m_players, m_graph);
        TwoTurnMoveEnumeration enemy2Turn = enumerator.enumerateAllMoves2Turn(player, m_players, m_graph);
        QMap<QString, int> player1Turn = enemy1Turn.getMaxReachabilityMap();
        QMap<QString, int> player2Turn = enemy2Turn.getMaxReachabilityMap();

        // Add sea zone troop projections for enemy
        QMap<QString, int> enemySea1Turn = enemy1Turn.getSeaZoneTroopProjection();
        QMap<QString, int> enemySea2Turn = enemy2Turn.getSeaZoneTroopProjection();
        for (auto it = enemySea1Turn.constBegin(); it != enemySea1Turn.constEnd(); ++it) {
            if (m_graph->isSeaTerritory(it.key())) {
                player1Turn[it.key()] = qMax(player1Turn.value(it.key(), 0), it.value());
            }
        }
        for (auto it = enemySea2Turn.constBegin(); it != enemySea2Turn.constEnd(); ++it) {
            if (m_graph->isSeaTerritory(it.key())) {
                player2Turn[it.key()] = qMax(player2Turn.value(it.key(), 0), it.value());
            }
        }

        for (auto it = player1Turn.constBegin(); it != player1Turn.constEnd(); ++it) {
            enemy1TurnMap[it.key()] = qMax(enemy1TurnMap.value(it.key(), 0), it.value());
        }
        for (auto it = player2Turn.constBegin(); it != player2Turn.constEnd(); ++it) {
            enemy2TurnMap[it.key()] = qMax(enemy2TurnMap.value(it.key(), 0), it.value());
        }
    }

    // Calculate enemy effective force strength: max(1-turn, 0.5 * 2-turn)
    QMap<QString, float> enemyStrength;
    for (auto it = enemy1TurnMap.constBegin(); it != enemy1TurnMap.constEnd(); ++it) {
        allTerritories.insert(it.key());
    }
    for (auto it = enemy2TurnMap.constBegin(); it != enemy2TurnMap.constEnd(); ++it) {
        allTerritories.insert(it.key());
    }
    for (const QString &t : allTerritories) {
        float oneTurn = static_cast<float>(enemy1TurnMap.value(t, 0));
        float twoTurn = static_cast<float>(enemy2TurnMap.value(t, 0)) * 0.5f;
        enemyStrength[t] = qMax(oneTurn, twoTurn);
    }

    // Get territories owned by current player (for vulnerability check)
    const QList<QString> &ownedTerritories = currentPlayer->getOwnedTerritories();
    QSet<QString> ownedSet(ownedTerritories.begin(), ownedTerritories.end());
    for (const QString &t : ownedTerritories) {
        allTerritories.insert(t);
    }

    // Color territories based on force ratio
    // Include sea territories for naval risk assessment
    for (const QString &territoryName : allTerritories) {
        Territory territory = m_graph->getTerritory(territoryName);
        if (territory.id <= 0 || territory.id > 60) continue;

        int row = territory.id - 1;

        float ourForce = ourStrength.value(territoryName, 0.0f);
        float enemyForce = enemyStrength.value(territoryName, 0.0f);

        // Skip if neither side can reach
        if (ourForce < 0.01f && enemyForce < 0.01f) {
            continue;
        }

        int r, g, b;

        if (ourForce < 0.01f && enemyForce > 0.01f) {
            // Enemy only can reach
            if (ownedSet.contains(territoryName)) {
                // We own it but can't reinforce - dark red (very vulnerable)
                r = 180; g = 0; b = 0;
            } else {
                // Enemy territory - red
                r = 255; g = 50; b = 50;
            }
        } else if (ourForce > 0.01f && enemyForce < 0.01f) {
            // We only can reach - green (safe)
            r = 0; g = 180; b = 0;
        } else {
            // Both can reach - color based on ratio (ourForce / enemyForce)
            // Ratio > 1 means we have advantage, < 1 means enemy has advantage
            float ratio = ourForce / enemyForce;

            // Map ratio to color:
            // ratio >= 2.0 -> bright green (safe)
            // ratio = 1.0 -> yellow (equal)
            // ratio <= 0.5 -> red (danger)
            if (ratio >= 2.0f) {
                // Strong advantage - green
                r = 0; g = 180; b = 0;
            } else if (ratio >= 1.0f) {
                // Slight advantage - green to yellow
                float t = (ratio - 1.0f) / 1.0f;  // 0 at ratio=1, 1 at ratio=2
                r = static_cast<int>((1.0f - t) * 255);
                g = static_cast<int>(180 + t * 75);  // 180 to 255
                b = 0;
            } else if (ratio >= 0.5f) {
                // Slight disadvantage - yellow to red
                float t = (ratio - 0.5f) / 0.5f;  // 0 at ratio=0.5, 1 at ratio=1
                r = 255;
                g = static_cast<int>(t * 200);  // 0 to 200
                b = 0;
            } else {
                // Strong disadvantage - red
                r = 255; g = 50; b = 50;
            }
        }

        m_ownershipImage.setPixelColor(5, row, QColor(r, g, b));
    }

    // Upload to texture
    m_ownershipTexture->setData(QOpenGLTexture::RGB, QOpenGLTexture::UInt8, m_ownershipImage.constBits());
    doneCurrent();

    qDebug() << "Updated risk level heat map using combined force strength";
}

void GameMapWidget::createIconResources()
{
    // Create icon shader
    m_iconShader = new QOpenGLShaderProgram(this);

    QString iconVertSource = loadShaderSource(":/shaders/shaders/icon.vert");
    QString iconFragSource = loadShaderSource(":/shaders/shaders/icon.frag");

    if (iconVertSource.isEmpty() || iconFragSource.isEmpty()) {
        qWarning() << "Failed to load icon shader source files";
        return;
    }

    if (!m_iconShader->addShaderFromSourceCode(QOpenGLShader::Vertex, iconVertSource)) {
        qWarning() << "Icon vertex shader compilation failed:" << m_iconShader->log();
        return;
    }

    if (!m_iconShader->addShaderFromSourceCode(QOpenGLShader::Fragment, iconFragSource)) {
        qWarning() << "Icon fragment shader compilation failed:" << m_iconShader->log();
        return;
    }

    if (!m_iconShader->link()) {
        qWarning() << "Icon shader linking failed:" << m_iconShader->log();
        return;
    }

    qDebug() << "Icon shader compiled and linked successfully";

    // Create line shader for roads (simple solid color)
    m_lineShader = new QOpenGLShaderProgram(this);

    const char* lineVertSource = R"(
        #version 330 core
        layout(location = 0) in vec2 position;
        void main() {
            gl_Position = vec4(position, 0.0, 1.0);
        }
    )";

    const char* lineFragSource = R"(
        #version 330 core
        uniform vec4 lineColor;
        out vec4 fragColor;
        void main() {
            fragColor = lineColor;
        }
    )";

    if (!m_lineShader->addShaderFromSourceCode(QOpenGLShader::Vertex, lineVertSource)) {
        qWarning() << "Line vertex shader compilation failed:" << m_lineShader->log();
    } else if (!m_lineShader->addShaderFromSourceCode(QOpenGLShader::Fragment, lineFragSource)) {
        qWarning() << "Line fragment shader compilation failed:" << m_lineShader->log();
    } else if (!m_lineShader->link()) {
        qWarning() << "Line shader linking failed:" << m_lineShader->log();
    } else {
        qDebug() << "Line shader compiled and linked successfully";
    }

    // Load city icon texture
    QImage cityImage = VoxelIcons::image(VoxelPieceKind::City, QChar(), 128);
    if (!cityImage.isNull()) {
        m_cityIconTexture = new QOpenGLTexture(cityImage.mirrored());
        m_cityIconTexture->setMinificationFilter(QOpenGLTexture::LinearMipMapLinear);
        m_cityIconTexture->setMagnificationFilter(QOpenGLTexture::Linear);
        m_cityIconTexture->setWrapMode(QOpenGLTexture::ClampToEdge);
        qDebug() << "City icon texture loaded:" << cityImage.size();
    } else {
        qWarning() << "Failed to load city icon texture";
    }

    // Load fortified city icon texture
    QImage fortifiedImage = VoxelIcons::image(VoxelPieceKind::WalledCity, QChar(), 128);
    if (!fortifiedImage.isNull()) {
        m_fortifiedCityIconTexture = new QOpenGLTexture(fortifiedImage.mirrored());
        m_fortifiedCityIconTexture->setMinificationFilter(QOpenGLTexture::LinearMipMapLinear);
        m_fortifiedCityIconTexture->setMagnificationFilter(QOpenGLTexture::Linear);
        m_fortifiedCityIconTexture->setWrapMode(QOpenGLTexture::ClampToEdge);
        qDebug() << "Fortified city icon texture loaded:" << fortifiedImage.size();
    } else {
        qWarning() << "Failed to load fortified city icon texture";
    }

    // Load burning city icon texture (for cities marked for destruction)
    QImage burningImage = VoxelIcons::image(VoxelPieceKind::BurningCity, QChar(), 128);
    if (!burningImage.isNull()) {
        m_burningCityIconTexture = new QOpenGLTexture(burningImage.mirrored());
        m_burningCityIconTexture->setMinificationFilter(QOpenGLTexture::LinearMipMapLinear);
        m_burningCityIconTexture->setMagnificationFilter(QOpenGLTexture::Linear);
        m_burningCityIconTexture->setWrapMode(QOpenGLTexture::ClampToEdge);
        qDebug() << "Burning city icon texture loaded:" << burningImage.size();
    } else {
        qWarning() << "Failed to load burning city icon texture";
    }

    // Load player-colored galley icon textures
    const char* galleyColorNames[NUM_PLAYER_COLORS] = {"red", "blue", "green", "yellow", "orange", "black"};
    for (int p = 0; p < NUM_PLAYER_COLORS; ++p) {
        QString path = QString(":/images/colored/galleyIcon_%1.png").arg(galleyColorNames[p]);
        // Voxel sprite in this color slot's player color (slots: red A, blue C, green B, yellow D, orange F, black E)
        QImage galleyImage = VoxelIcons::image(VoxelPieceKind::Galley, QLatin1Char("ACBDFE"[p]), 128);
        if (!galleyImage.isNull()) {
            m_galleyIconTextures[p] = new QOpenGLTexture(galleyImage.mirrored());
            m_galleyIconTextures[p]->setMinificationFilter(QOpenGLTexture::LinearMipMapLinear);
            m_galleyIconTextures[p]->setMagnificationFilter(QOpenGLTexture::Linear);
            m_galleyIconTextures[p]->setWrapMode(QOpenGLTexture::ClampToEdge);
        } else {
            qWarning() << "Failed to load galley icon texture:" << path;
        }
    }
    qDebug() << "Galley icon textures loaded";

    // Load player-colored unit icon textures
    // Unit types: 0=Caesar, 1=General, 2=Infantry, 3=Cavalry, 4=Catapult
    // Player colors: 0=red, 1=blue, 2=green, 3=yellow, 4=orange, 5=black
    const char* unitNames[NUM_UNIT_TYPES] = {"ceasar", "general", "infantry", "cavalry", "catapult"};
    const char* colorNames[NUM_PLAYER_COLORS] = {"red", "blue", "green", "yellow", "orange", "black"};

    for (int u = 0; u < NUM_UNIT_TYPES; ++u) {
        for (int p = 0; p < NUM_PLAYER_COLORS; ++p) {
            QString path = QString(":/images/colored/%1Icon_%2.png").arg(unitNames[u]).arg(colorNames[p]);
            static const VoxelPieceKind unitKinds[NUM_UNIT_TYPES] = {
                VoxelPieceKind::Caesar, VoxelPieceKind::Centurion, VoxelPieceKind::Legionary,
                VoxelPieceKind::Eques, VoxelPieceKind::Onager,
            };
            QImage image = VoxelIcons::image(unitKinds[u], QLatin1Char("ACBDFE"[p]), 128);
            if (!image.isNull()) {
                m_unitIconTextures[u][p] = new QOpenGLTexture(image.mirrored());
                m_unitIconTextures[u][p]->setMinificationFilter(QOpenGLTexture::LinearMipMapLinear);
                m_unitIconTextures[u][p]->setMagnificationFilter(QOpenGLTexture::Linear);
                m_unitIconTextures[u][p]->setWrapMode(QOpenGLTexture::ClampToEdge);
            } else {
                qWarning() << "Failed to load unit icon texture:" << path;
            }
        }
    }
    qDebug() << "Unit icon textures loaded";

    // Create VAO and VBO for icon rendering (dynamic, will be updated each frame)
    m_iconVao.create();
    m_iconVbo.create();
    m_iconVbo.setUsagePattern(QOpenGLBuffer::DynamicDraw);

    qDebug() << "Icon resources created";
}

void GameMapWidget::renderRoads()
{
    if (!m_lineShader || !m_graph) {
        return;
    }

    // Collect all road segments from all players
    struct RoadSegment {
        QPointF from;
        QPointF to;
        int fromId;
        int toId;
        QString key;   // "A|B", names sorted
    };
    QList<RoadSegment> segments;

    for (Player *player : m_players) {
        QList<QPair<QString, QString>> playerRoads = m_graph->getRoadSegments(player);
        for (const auto &road : playerRoads) {
            Territory fromTerritory = m_graph->getTerritory(road.first);
            Territory toTerritory = m_graph->getTerritory(road.second);
            if (!fromTerritory.name.isEmpty() && !toTerritory.name.isEmpty()) {
                RoadSegment seg;
                seg.from = cityAnchor(fromTerritory);
                seg.to = cityAnchor(toTerritory);
                seg.fromId = fromTerritory.id;
                seg.toId = toTerritory.id;
                seg.key = road.first < road.second ? road.first + "|" + road.second
                                                   : road.second + "|" + road.first;
                segments.append(seg);
            }
        }
    }

    // With voxel pieces on, roads are paving stones drawn with the pieces (pass 3).
    // They form one network: a new road is routed to share road already built where
    // that paves less, so roads meet at junctions. New roads are added to the network
    // as they are built; it is rebuilt from scratch only when a road goes away. The GPU
    // copy is only replaced when the set of roads changes.
    if (useVoxelPieces()) {
        QStringList keys;
        for (const RoadSegment &seg : segments) keys << seg.key;
        keys.sort();
        keys.removeDuplicates();
        const QString roadSetKey = keys.join(QLatin1Char(','));
        if (roadSetKey != m_roadSetKey || !m_roadStonesUploaded) {
            if (m_seaIds.isEmpty()) {
                for (int id = 1; id < 256; ++id) {
                    const QString name = m_graph->getTerritoryNameById(id);
                    if (!name.isEmpty() && m_graph->isSeaTerritory(name)) m_seaIds.insert(id);
                }
            }
            const QSet<QString> wanted(keys.begin(), keys.end());
            bool grows = !m_roadNetworkKeys.isEmpty();
            for (const QString &key : m_roadNetworkKeys) grows = grows && wanted.contains(key);
            if (!grows) {
                m_roadNetwork = VoxelRoads::Network(m_indexImage, m_seaIds);
                m_roadNetworkKeys.clear();
            }

            // Shortest roads first, so longer ones can join them.
            QVector<RoadSegment> fresh;
            QSet<QString> added(m_roadNetworkKeys.begin(), m_roadNetworkKeys.end());
            for (const RoadSegment &seg : segments) {
                if (added.contains(seg.key)) continue;
                added.insert(seg.key);
                fresh << seg;
            }
            std::sort(fresh.begin(), fresh.end(), [](const RoadSegment &a, const RoadSegment &b) {
                const double la = QLineF(a.from, a.to).length(), lb = QLineF(b.from, b.to).length();
                return la != lb ? la < lb : a.key < b.key;
            });
            for (const RoadSegment &seg : fresh) {
                m_roadNetwork.add({seg.fromId, seg.from, seg.toId, seg.to});
                m_roadNetworkKeys << seg.key;
            }

            m_voxelRenderer.setRoadStones(m_roadNetwork.stones());
            m_roadSetKey = roadSetKey;
            m_roadStonesUploaded = true;
        }
        return;
    }

    if (segments.isEmpty()) {
        return;
    }

    // Enable alpha blending
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

    m_lineShader->bind();

    // Light gray color with some transparency
    m_lineShader->setUniformValue("lineColor", QVector4D(0.7f, 0.7f, 0.7f, 0.8f));

    // Road thickness in map pixels
    const float roadThickness = 8.0f;

    // Draw each road segment as a thick line (quad)
    m_iconVao.bind();
    m_iconVbo.bind();

    for (const RoadSegment &seg : segments) {
        // Calculate direction vector
        float dx = seg.to.x() - seg.from.x();
        float dy = seg.to.y() - seg.from.y();
        float length = qSqrt(dx * dx + dy * dy);
        if (length < 0.001f) continue;

        // Perpendicular vector for thickness
        float perpX = -dy / length * roadThickness / 2.0f;
        float perpY = dx / length * roadThickness / 2.0f;

        // Convert to NDC
        auto toNDC = [this](float x, float y) -> QPointF {
            float ndcX = (x / m_mapSize.width()) * 2.0f - 1.0f;
            float ndcY = 1.0f - (y / m_mapSize.height()) * 2.0f;
            return QPointF(ndcX, ndcY);
        };

        QPointF p1 = toNDC(seg.from.x() + perpX, seg.from.y() + perpY);
        QPointF p2 = toNDC(seg.from.x() - perpX, seg.from.y() - perpY);
        QPointF p3 = toNDC(seg.to.x() - perpX, seg.to.y() - perpY);
        QPointF p4 = toNDC(seg.to.x() + perpX, seg.to.y() + perpY);

        // Create quad vertices (two triangles)
        float vertices[] = {
            (float)p1.x(), (float)p1.y(),
            (float)p2.x(), (float)p2.y(),
            (float)p3.x(), (float)p3.y(),
            (float)p1.x(), (float)p1.y(),
            (float)p3.x(), (float)p3.y(),
            (float)p4.x(), (float)p4.y(),
        };

        m_iconVbo.allocate(vertices, sizeof(vertices));

        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 2 * sizeof(float), nullptr);

        glDrawArrays(GL_TRIANGLES, 0, 6);
    }

    m_iconVbo.release();
    m_iconVao.release();
    m_lineShader->release();
}

void GameMapWidget::buildSpreadCandidates()
{
    m_spreadCandidates.clear();
    if (m_indexImage.isNull()) {
        return;
    }

    const int w = m_indexImage.width(), h = m_indexImage.height();
    auto idAt = [&](int x, int y) -> int {
        if (x < 0 || y < 0 || x >= w || y >= h) return 0;
        return m_indexImage.constScanLine(y)[x];  // Format_Grayscale8: one byte per pixel
    };

    // Eight directions to probe for the border.
    const float dirs[8][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1},
                              {0.707f, 0.707f}, {-0.707f, 0.707f}, {0.707f, -0.707f}, {-0.707f, -0.707f}};
    const int step = 8;
    const int ringStep = 6, maxRing = 72;

    for (int y = step / 2; y < h; y += step) {
        for (int x = step / 2; x < w; x += step) {
            const int id = idAt(x, y);
            if (id == 0) continue;

            // Distance to the border: the first ring on which some direction leaves the territory.
            float edge = static_cast<float>(maxRing);
            for (int r = ringStep; r <= maxRing; r += ringStep) {
                bool outside = false;
                for (const auto &d : dirs) {
                    if (idAt(x + qRound(d[0] * r), y + qRound(d[1] * r)) != id) {
                        outside = true;
                        break;
                    }
                }
                if (outside) {
                    edge = static_cast<float>(r - ringStep / 2);
                    break;
                }
            }
            m_spreadCandidates[id].append(SpreadCandidate{QPointF(x, y), edge});
        }
    }
    m_spreadCache.clear();
}

// How pieces walk to a new territory: seconds to gather round the leader, marching speed
// (map pixels / s, with limits on the march's length), seconds to spread out on arrival,
// and the gap between pieces in the marching group (fraction of the icon size).
constexpr double MOVE_GATHER = 0.45;
constexpr double MOVE_SPEED = 260.0;
constexpr double MOVE_MARCH_MIN = 0.6;
constexpr double MOVE_MARCH_MAX = 2.5;
constexpr double MOVE_DISPERSE = 0.45;
constexpr double MOVE_SPACING = 0.5;

void GameMapWidget::updatePieceMoves(const QVector<PieceSpot> &spots)
{
    const double now = m_moveClock.elapsed() / 1000.0;
    for (auto it = m_moves.begin(); it != m_moves.end();) {
        const PieceMove &m = it.value();
        if (now >= m.startTime + m.gather + m.march + m.disperse) it = m_moves.erase(it);
        else ++it;
    }

    // Pieces drawn in another territory last frame have moved. Group them by owner and
    // by where they came from and went to: each group walks together.
    QMap<QString, QVector<int>> groups;
    for (int i = 0; i < spots.size(); ++i) {
        const PieceSpot &s = spots[i];
        const auto was = m_shownTerritory.constFind(s.piece);
        if (was == m_shownTerritory.constEnd() || was.value() == s.territory || !m_shownPos.contains(s.piece)) continue;
        groups[QStringLiteral("%1|%2|%3").arg(reinterpret_cast<quintptr>(s.owner)).arg(was.value(), s.territory)] << i;
    }

    for (auto g = groups.cbegin(); g != groups.cend(); ++g) {
        QVector<int> members = g.value();

        // The group forms up round its leader (a Caesar or general), or round its middle.
        int leader = -1;
        for (int i : members) {
            if (spots[i].leader) {
                leader = i;
                break;
            }
        }
        QPointF anchorFrom(0, 0), anchorTo(0, 0);
        if (leader >= 0) {
            anchorFrom = m_shownPos.value(spots[leader].piece);
            anchorTo = spots[leader].pos;
        } else {
            for (int i : members) {
                anchorFrom += m_shownPos.value(spots[i].piece);
                anchorTo += spots[i].pos;
            }
            anchorFrom /= members.size();
            anchorTo /= members.size();
        }

        // Places in the group: the leader in the middle, the rest in rings round it, the
        // pieces nearest the leader taking the inner places.
        std::sort(members.begin(), members.end(), [&](int a, int b) {
            if ((a == leader) != (b == leader)) return a == leader;
            const QPointF da = m_shownPos.value(spots[a].piece) - anchorFrom;
            const QPointF db = m_shownPos.value(spots[b].piece) - anchorFrom;
            return QPointF::dotProduct(da, da) < QPointF::dotProduct(db, db);
        });
        const double gap = MOVE_SPACING * m_shownSize.value(spots[members.first()].piece, spots[members.first()].size);
        QVector<QPointF> places;
        if (leader < 0) places << QPointF(0, 0);
        for (int ring = (leader >= 0 ? 0 : 1); places.size() < members.size(); ++ring) {
            if (ring == 0) {
                places << QPointF(0, 0);
                continue;
            }
            const int ringSize = 6 * ring;
            for (int k = 0; k < ringSize && places.size() < members.size(); ++k) {
                const double a = (k + 0.5 * (ring % 2)) * 2.0 * M_PI / ringSize;
                places << QPointF(std::cos(a), std::sin(a)) * (ring * gap);
            }
        }

        const double march = qBound(MOVE_MARCH_MIN, QLineF(anchorFrom, anchorTo).length() / MOVE_SPEED, MOVE_MARCH_MAX);
        for (int k = 0; k < members.size(); ++k) {
            const PieceSpot &s = spots[members[k]];
            PieceMove m;
            m.start = m_shownPos.value(s.piece);
            m.offset = places[k];
            m.anchorFrom = anchorFrom;
            m.anchorTo = anchorTo;
            m.end = s.pos;
            m.startSize = m_shownSize.value(s.piece, s.size);
            m.endSize = s.size;
            m.startLift = m_shownLift.value(s.piece, 0.0f);
            m.endLift = s.lift;
            m.startTime = now;
            m.gather = MOVE_GATHER;
            m.march = march;
            m.disperse = MOVE_DISPERSE;
            m_moves.insert(s.piece, m);
        }
    }

    // Pieces that stayed put but whose spot changed (the territory's pieces were spread
    // out again as others left or arrived) slide over to it.
    for (const PieceSpot &s : spots) {
        // (Not aboard a galley: those ride along with it.)
        if (s.aboard || m_moves.contains(s.piece) || m_shownTerritory.value(s.piece) != s.territory) continue;
        const auto shownAt = m_shownPos.constFind(s.piece);
        if (shownAt == m_shownPos.constEnd() || QLineF(shownAt.value(), s.pos).length() < 2.0) continue;
        PieceMove m;
        m.start = shownAt.value();
        m.offset = QPointF(0, 0);
        m.anchorFrom = m.anchorTo = shownAt.value();   // no gathering or marching: straight there
        m.end = s.pos;
        m.startSize = m.endSize = s.size;
        m.startLift = m.endLift = s.lift;
        m.startTime = now;
        m.gather = 0.0;
        m.march = 0.0;
        m.disperse = MOVE_DISPERSE;
        m_moves.insert(s.piece, m);
    }

    // Remember where each piece is drawn this frame; forget pieces no longer drawn.
    QHash<const GamePiece*, QString> territories;
    QHash<const GamePiece*, QPointF> shown;
    QHash<const GamePiece*, float> shownSize, shownLift;
    for (const PieceSpot &s : spots) {
        QPointF p = s.pos;
        float yaw = 0.0f, size = s.size, lift = s.lift;
        movingPiece(s.piece, &p, &yaw, &size, &lift);
        territories.insert(s.piece, s.territory);
        shown.insert(s.piece, p);
        shownSize.insert(s.piece, size);
        shownLift.insert(s.piece, lift);
    }
    for (auto it = m_moves.begin(); it != m_moves.end();) {
        if (!territories.contains(it.key())) it = m_moves.erase(it);
        else ++it;
    }
    m_shownTerritory = territories;
    m_shownPos = shown;
    m_shownSize = shownSize;
    m_shownLift = shownLift;

    if (m_moves.isEmpty() && m_galleySails.isEmpty() && m_incomeSlides.isEmpty() && !m_anyDisputed) m_moveTimer.stop();
    else if (!m_moveTimer.isActive()) m_moveTimer.start();
}

// How galleys sail between sea zones (by sea, round the land: see VoxelRoads::SeaChart):
// speed in map pixels / s along the course, with limits on how long a passage takes, and
// the fraction of it spent turning onto the course and back.
constexpr double SAIL_SPEED = 240.0;
constexpr double SAIL_MIN = 0.8;
constexpr double SAIL_MAX = 5.0;   // long enough to round Italy at a steady pace
constexpr double SAIL_TURN = 0.18;
constexpr double SAIL_LOOK = 15.0;   // map pixels ahead and behind, for the heading on a curve

void GameMapWidget::sailGalley(const GamePiece *galley, QPointF *pos, float *yawDegrees)
{
    const double now = m_moveClock.elapsed() / 1000.0;
    const QPointF target = *pos;
    const float restYaw = *yawDegrees;

    // A new spot (the galley moved, or was moved again mid-passage): set sail from
    // wherever it is shown now, by sea, round the land. A galley seen for the first
    // time just appears.
    auto sail = m_galleySails.find(galley);
    const bool heading = sail != m_galleySails.end() && QLineF(sail->to, target).length() <= 1.0;
    if (!heading) {
        const auto shown = m_galleyShownPos.constFind(galley);
        if (shown != m_galleyShownPos.constEnd() && QLineF(shown.value(), target).length() > 2.0) {
            if (m_seaChart.isNull() && !m_indexImage.isNull()) {
                QSet<int> seaIds = m_seaIds;
                if (seaIds.isEmpty()) {
                    for (int id = 1; id < 256; ++id) {
                        const QString name = m_graph->getTerritoryNameById(id);
                        if (!name.isEmpty() && m_graph->isSeaTerritory(name)) seaIds.insert(id);
                    }
                }
                m_seaChart = VoxelRoads::SeaChart(m_indexImage, seaIds);
            }
            GalleySail s;
            s.to = target;
            s.course = m_seaChart.route(shown.value(), target);
            s.along.reserve(s.course.size());
            double length = 0.0;
            for (int i = 0; i < s.course.size(); ++i) {
                if (i > 0) length += QLineF(s.course[i - 1], s.course[i]).length();
                s.along << length;
            }
            s.startTime = now;
            s.duration = qBound(SAIL_MIN, length / SAIL_SPEED, SAIL_MAX);
            sail = m_galleySails.insert(galley, s);
        } else {
            m_galleySails.remove(galley);
            sail = m_galleySails.end();
        }
    }

    if (sail != m_galleySails.end()) {
        const double u = (now - sail->startTime) / sail->duration;
        if (u >= 1.0 || sail->course.size() < 2) {
            m_galleySails.erase(sail);
        } else {
            const double t = qMax(0.0, u);
            const double eased = t * t * (3.0 - 2.0 * t);
            const QVector<QPointF> &course = sail->course;
            const QVector<double> &along = sail->along;
            auto at = [&](double s) {
                s = qBound(0.0, s, along.last());
                int i = static_cast<int>(std::upper_bound(along.begin(), along.end(), s) - along.begin());
                i = qBound(1, i, static_cast<int>(course.size()) - 1);
                const double seg = along[i] - along[i - 1];
                const double f = seg > 1e-9 ? (s - along[i - 1]) / seg : 0.0;
                return course[i - 1] + (course[i] - course[i - 1]) * f;
            };
            const double s = eased * along.last();
            *pos = at(s);

            // Bow along the course (yaw: forward is (sin a, cos a), x east, y south),
            // turning onto it at the start and back to the usual heading at the end.
            const QPointF d = at(s + SAIL_LOOK) - at(s - SAIL_LOOK);
            if (QPointF::dotProduct(d, d) > 1e-6) {
                const float bearing = static_cast<float>(qRadiansToDegrees(std::atan2(d.x(), d.y())));
                float turn = 1.0f;
                if (t < SAIL_TURN) turn = static_cast<float>(t / SAIL_TURN);
                else if (t > 1.0 - SAIL_TURN) turn = static_cast<float>((1.0 - t) / SAIL_TURN);
                turn = turn * turn * (3.0f - 2.0f * turn);
                const float delta = std::remainder(bearing - restYaw, 360.0f);   // the short way round
                *yawDegrees = restYaw + delta * turn;
            }
        }
    }
    m_galleyShownPos.insert(galley, *pos);
}

bool GameMapWidget::movingPiece(const GamePiece *piece, QPointF *pos, float *yawDegrees, float *size, float *lift) const
{
    const auto it = m_moves.constFind(piece);
    if (it == m_moves.constEnd()) return false;
    const PieceMove &m = it.value();

    // Gather into the group, march with it, spread out to its spot; each leg eased.
    const double t = m_moveClock.elapsed() / 1000.0 - m.startTime;
    // The group closes up or opens out as its pieces shrink or grow on the way.
    const double spread = m.startSize > 0.0f ? m.endSize / m.startSize : 1.0;
    const QPointF placeFrom = m.anchorFrom + m.offset, placeTo = m.anchorTo + m.offset * spread;
    QPointF a, b;
    double u;
    if (t < m.gather) {
        a = m.start;
        b = placeFrom;
        u = t / m.gather;
    } else if (t < m.gather + m.march) {
        a = placeFrom;
        b = placeTo;
        u = (t - m.gather) / m.march;
    } else {
        a = placeTo;
        b = m.end;
        u = (t - m.gather - m.march) / m.disperse;
    }
    u = qBound(0.0, u, 1.0);
    const double eased = u * u * (3.0 - 2.0 * u);
    *pos = a + (b - a) * eased;

    // Size and height change on the march (shrinking onto a galley's deck, or growing
    // back on landing): full size while gathering, the new size once spreading out.
    const double sizing = t < m.gather ? 0.0 : t < m.gather + m.march ? eased : 1.0;
    *size = static_cast<float>(m.startSize + (m.endSize - m.startSize) * sizing);
    *lift = static_cast<float>(m.startLift + (m.endLift - m.startLift) * sizing);

    // Face the way it is walking (yaw: forward is (sin a, cos a), x east, y south).
    const QPointF d = b - a;
    if (QPointF::dotProduct(d, d) > 1.0)
        *yawDegrees = static_cast<float>(qRadiansToDegrees(std::atan2(d.x(), d.y())));
    return true;
}

void GameMapWidget::arrangeBattle(const Territory &territory, const QVector<GamePiece*> &pieces,
                                  const QVector<Player*> &owners, QList<QPointF> &positions,
                                  QVector<float> &facing) const
{
    const int n = std::min({static_cast<int>(pieces.size()), static_cast<int>(owners.size()),
                            static_cast<int>(positions.size()), static_cast<int>(facing.size())});
    QVector<Player*> present;
    for (int i = 0; i < n; ++i)
        if (owners[i] && !present.contains(owners[i])) present << owners[i];
    if (present.size() < 2) return;

    // The territory a player's leaders moved in from (the most common one), if any.
    auto originOf = [&](Player *player) -> QString {
        QMap<QString, int> votes;   // sorted, so ties go the same way every frame
        for (int i = 0; i < n; ++i) {
            if (owners[i] != player) continue;
            QString from;
            if (auto *caesar = dynamic_cast<CaesarPiece*>(pieces[i])) from = caesar->getLastTerritoryName();
            else if (auto *general = dynamic_cast<GeneralPiece*>(pieces[i])) from = general->getLastTerritoryName();
            if (!from.isEmpty() && from != territory.name) votes[from]++;
        }
        QString best;
        int bestVotes = 0;
        for (auto it = votes.cbegin(); it != votes.cend(); ++it) {
            if (it.value() > bestVotes) {
                best = it.key();
                bestVotes = it.value();
            }
        }
        return best;
    };

    // The defender holds the territory; the attacker is the player on turn, else the
    // one who moved in, else any other player present.
    Player *defender = nullptr;
    for (Player *p : present)
        if (p->getOwnedTerritories().contains(territory.name)) defender = p;
    Player *attacker = nullptr;
    for (Player *p : present)
        if (p != defender && p->isMyTurn()) attacker = p;
    if (!attacker) {
        for (Player *p : present) {
            if (p != defender && !originOf(p).isEmpty()) {
                attacker = p;
                break;
            }
        }
    }
    if (!attacker) {
        for (Player *p : present) {
            if (p != defender) {
                attacker = p;
                break;
            }
        }
    }
    if (!attacker) return;

    // The direction of the attack: from the territory the attacker came in from (or,
    // failing that, a neighbor the attacker holds) toward the armies here.
    QString origin = originOf(attacker);
    if (origin.isEmpty()) {
        QStringList held;
        for (const QString &nb : m_graph->getNeighbors(territory.name))
            if (attacker->getOwnedTerritories().contains(nb)) held << nb;
        held.sort();
        if (!held.isEmpty()) origin = held.first();
    }
    QPointF here(0, 0);
    for (int i = 0; i < n; ++i) here += positions[i];
    here /= n;
    QPointF dir(1, 0);   // no idea where they came from: attack from the west
    if (!origin.isEmpty()) {
        const Territory from = m_graph->getTerritory(origin);
        if (!from.name.isEmpty()) {
            const QPointF d = here - from.centroid;
            const double len = std::hypot(d.x(), d.y());
            if (len > 1e-6) dir = d / len;
        }
    }

    // Split the spots across the line of attack: the attackers take the ones nearest
    // where they came from, the defenders the rest.
    QVector<int> order(n);
    for (int i = 0; i < n; ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](int a, int b) {
        return QPointF::dotProduct(positions[a], dir) < QPointF::dotProduct(positions[b], dir);
    });
    const QList<QPointF> spots = positions;
    int next = 0;
    for (int pass = 0; pass < 2; ++pass) {
        for (int i = 0; i < n; ++i) {
            if ((owners[i] == attacker) != (pass == 0)) continue;
            positions[i] = spots[order[next++]];
        }
    }

    // Attackers face along the attack, backs to where they came from; defenders face them.
    // Yaw a: forward is (sin a, cos a) in map axes (x east, y south).
    const float attackYaw = static_cast<float>(qRadiansToDegrees(std::atan2(dir.x(), dir.y())));
    for (int i = 0; i < n; ++i)
        facing[i] = owners[i] == attacker ? attackYaw : attackYaw + 180.0f;
}

QList<QPointF> GameMapWidget::spreadPositions(const Territory &territory, int count, const QPointF &cityPos,
                                              float cityRadius, float pieceSize)
{
    QList<QPointF> result;
    if (count <= 0) {
        return result;
    }

    const bool hasCity = cityRadius > 0.0f;
    const QString cacheKey = QString("%1|%2|%3|%4").arg(territory.id).arg(count)
                                 .arg(hasCity ? qRound(cityRadius) : 0).arg(qRound(pieceSize));
    auto cached = m_spreadCache.constFind(cacheKey);
    if (cached != m_spreadCache.constEnd()) {
        return cached.value();
    }

    if (m_spreadCandidates.isEmpty()) {
        buildSpreadCandidates();
    }
    const QVector<SpreadCandidate> all = m_spreadCandidates.value(territory.id);

    // Pieces are taller than they are wide, so vertical gaps count for less: the
    // layout then leaves more room between pieces stacked north-south.
    auto dist2 = [](const QPointF &a, const QPointF &b) -> float {
        const float dx = static_cast<float>(a.x() - b.x());
        const float dy = static_cast<float>(a.y() - b.y()) * 0.7f;
        return dx * dx + dy * dy;
    };
    auto clearOfCity = [&](const QPointF &p) {
        return !hasCity || QLineF(p, cityPos).length() >= cityRadius;
    };

    // Usable spots: away from the border and the city. Small territories relax the
    // border margin until there is room to choose from.
    QVector<QPointF> cands;
    for (float margin = pieceSize * 0.35f; ; margin *= 0.5f) {
        cands.clear();
        for (const SpreadCandidate &c : all) {
            if (c.edgeDistance >= margin && clearOfCity(c.pos)) cands.append(c.pos);
        }
        if (cands.size() >= count * 4 || margin < 2.0f) break;
    }

    if (cands.size() < count) {
        // Too small to spread out: a tight ring round the centroid (or the city).
        const float radius = hasCity ? cityRadius : pieceSize * 0.3f;
        for (int i = 0; i < count; ++i) {
            const float angle = (count == 1 && !hasCity) ? 0.0f : i * 2.0f * float(M_PI) / count - float(M_PI) / 2;
            const float r = (count == 1 && !hasCity) ? 0.0f : radius;
            result.append((hasCity ? cityPos : territory.centroid) + QPointF(r * qCos(angle), r * qSin(angle)));
        }
        m_spreadCache.insert(cacheKey, result);
        return result;
    }

    // Seed with farthest-point sampling: start nearest the centroid (or, with a city,
    // as far from it as possible), then keep taking the spot farthest from all others.
    QVector<QPointF> sites;
    QVector<float> nearest(cands.size(), std::numeric_limits<float>::max());
    auto absorb = [&](const QPointF &p) {
        for (int i = 0; i < cands.size(); ++i) nearest[i] = qMin(nearest[i], dist2(cands[i], p));
    };
    if (hasCity) {
        absorb(cityPos);
    } else {
        int best = 0;
        for (int i = 1; i < cands.size(); ++i) {
            if (dist2(cands[i], territory.centroid) < dist2(cands[best], territory.centroid)) best = i;
        }
        sites.append(cands[best]);
        absorb(cands[best]);
    }
    while (sites.size() < count) {
        int best = 0;
        for (int i = 1; i < cands.size(); ++i) {
            if (nearest[i] > nearest[best]) best = i;
        }
        sites.append(cands[best]);
        absorb(cands[best]);
    }

    // Lloyd relaxation: move each piece to the middle of the spots closest to it, so
    // every piece gets an even share of the territory. The city keeps its own share.
    for (int iter = 0; iter < 8; ++iter) {
        QVector<QPointF> sum(count, QPointF(0, 0));
        QVector<int> n(count, 0);
        for (const QPointF &c : cands) {
            int best = 0;
            float bestD = dist2(c, sites[0]);
            for (int s = 1; s < count; ++s) {
                const float d = dist2(c, sites[s]);
                if (d < bestD) { bestD = d; best = s; }
            }
            if (hasCity && dist2(c, cityPos) < bestD) continue;
            sum[best] += c;
            ++n[best];
        }
        for (int s = 0; s < count; ++s) {
            if (n[s] == 0) continue;
            const QPointF target = sum[s] / n[s];
            // Snap back onto a usable spot (a cluster's centre can fall outside a curved territory).
            int best = 0;
            for (int i = 1; i < cands.size(); ++i) {
                if (dist2(cands[i], target) < dist2(cands[best], target)) best = i;
            }
            sites[s] = cands[best];
        }
    }

    for (const QPointF &p : sites) result.append(p);
    m_spreadCache.insert(cacheKey, result);
    return result;
}

bool GameMapWidget::useVoxelPieces() const
{
    return m_voxelPiecesEnabled && m_voxelRenderer.isReady();
}

void GameMapWidget::renderVoxelPieces()
{
    if (!useVoxelPieces() || (m_voxelQueue.isEmpty() && m_debris.isEmpty() && !m_voxelRenderer.hasRoadStones())) {
        return;
    }
    m_voxelRenderer.render(m_voxelQueue, m_debris.cubes(), m_mvpMatrix, m_mapSize);
}

void GameMapWidget::explodePiece(GamePiece *piece)
{
    if (!piece || !useVoxelPieces() || m_destroyedPieces.contains(piece)) return;
    auto it = m_pieceInstances.constFind(piece);
    if (it == m_pieceInstances.constEnd()) return;   // not on screen (e.g. aboard a galley)

    float voxelSize = 1.0f;
    const QVector<VoxelPieceRenderer::WorldVoxel> voxels = m_voxelRenderer.worldVoxels(it.value(), &voxelSize);
    const bool overWater = m_graph && m_graph->isSeaTerritory(piece->getTerritoryName());
    m_debris.explode(voxels, voxelSize, it.value().brightness, overWater);

    m_destroyedPieces.insert(piece);
    if (!m_debrisTimer.isActive()) {
        m_debrisClock.start();
        m_debrisTimer.start();
    }
    update();
}

// Blowing up a city: the zoom in, a pause on the burning city, the blast, and time to
// watch the debris fall before the next city (or the zoom back out).
constexpr int DEMOLISH_ZOOM_MS = 800;
constexpr int DEMOLISH_PAUSE_MS = 500;
constexpr int DEMOLISH_WATCH_MS = 2200;
constexpr float DEMOLISH_ZOOM = 3.0f;

void GameMapWidget::demolishCity(const QString &territoryName, Player *owner)
{
    if (!m_graph) return;
    const Territory territory = m_graph->getTerritory(territoryName);
    if (territory.name.isEmpty()) return;

    // The city as renderCityIcons() draws one marked for destruction.
    const float areaRatio = static_cast<float>(territory.area) / 50000.0f;
    Demolition d;
    d.territory = territoryName;
    d.inst.kind = VoxelPieceKind::BurningCity;
    d.inst.mapPos = cityAnchor(territory);
    d.inst.sizePx = m_iconSize * CITY_SCALE * qBound(0.75f, qSqrt(areaRatio), 2.0f);
    d.inst.teamColor = owner ? VoxelPieceRenderer::teamColorForPlayer(owner->getId()) : QColor(128, 128, 128);
    d.inst.brightness = 1.0f;
    m_demolitions.append(d);
    update();

    if (!m_demolitionRunning) runNextDemolition();
}

void GameMapWidget::runNextDemolition()
{
    if (m_demolitions.isEmpty()) {
        m_demolitionRunning = false;
        animateResetView();
        return;
    }
    m_demolitionRunning = true;

    // Zoom in on the city, as for a battle.
    const QPointF at = m_demolitions.first().inst.mapPos;
    const QPointF centre(at.x() / m_mapSize.width() * 2.0 - 1.0, 1.0 - at.y() / m_mapSize.height() * 2.0);
    animateViewTo(centre, DEMOLISH_ZOOM, DEMOLISH_ZOOM_MS);

    QTimer::singleShot(DEMOLISH_ZOOM_MS + DEMOLISH_PAUSE_MS, this, [this]() {
        if (m_demolitions.isEmpty()) {
            runNextDemolition();
            return;
        }
        const Demolition d = m_demolitions.takeFirst();
        if (useVoxelPieces()) {
            float voxelSize = 1.0f;
            const QVector<VoxelPieceRenderer::WorldVoxel> voxels = m_voxelRenderer.worldVoxels(d.inst, &voxelSize);
            m_debris.explode(voxels, voxelSize, d.inst.brightness, false, VoxelDebris::Style::Blast);
            if (!m_debrisTimer.isActive()) {
                m_debrisClock.start();
                m_debrisTimer.start();
            }
        }
        update();
        QTimer::singleShot(DEMOLISH_WATCH_MS, this, [this]() { runNextDemolition(); });
    });
}

void GameMapWidget::onDebrisTick()
{
    const float dt = m_debrisClock.restart() / 1000.0f;
    if (!m_debris.step(dt)) {
        m_debrisTimer.stop();
    }
    update();
}

// Lays out cities, galleys and units. With voxel pieces on, each one is queued for
// renderVoxelPieces() (drawn after the map reaches the screen) instead of drawing its
// flat icon into the FBO; the layout is the same either way.
void GameMapWidget::renderCityIcons()
{
    m_voxelQueue.clear();
    m_pieceInstances.clear();
    const bool voxels = useVoxelPieces();
    // Exploded pieces still in their owner's lists keep their layout slot but are not drawn.
    // Once a piece is gone from the lists it is dropped from m_destroyedPieces.
    QSet<const GamePiece*> stillDestroyed;
    auto queueVoxel = [this, &stillDestroyed](VoxelPieceKind kind, const QPointF &pos, float size, Player *owner,
                                              const GamePiece *piece = nullptr,
                                              float yawDegrees = std::numeric_limits<float>::quiet_NaN(),
                                              float lift = 0.0f, float hop = 0.0f, float brandish = -1.0f) {
        if (piece && m_destroyedPieces.contains(piece)) {
            stillDestroyed.insert(piece);
            return;
        }
        VoxelPieceRenderer::Instance inst;
        inst.kind = kind;
        inst.mapPos = pos;
        inst.sizePx = size;
        inst.teamColor = owner ? VoxelPieceRenderer::teamColorForPlayer(owner->getId()) : QColor(128, 128, 128);
        inst.brightness = (owner && owner->isMyTurn()) ? 1.0f : 0.65f;
        inst.yawDegrees = yawDegrees;
        inst.lift = lift;
        inst.hop = hop;
        inst.brandish = brandish;
        m_voxelQueue.append(inst);
        if (piece) m_pieceInstances.insert(piece, inst);
    };
    // Runs on every return path below.
    struct PruneDestroyed {
        QSet<const GamePiece*> &target;
        QSet<const GamePiece*> &kept;
        bool active;
        ~PruneDestroyed() { if (active) target = kept; }
    } pruneDestroyed{m_destroyedPieces, stillDestroyed, voxels};

    // Cities being blown up (demolishCity) stand, burning, until their blast.
    if (voxels) {
        for (const Demolition &d : m_demolitions) m_voxelQueue.append(d.inst);
    }

    // Each player's standard stands on the coin of the income track (along the bottom of the
    // map) that matches their income; players on the same coin stand side by side.
    if (voxels && !m_incomeTrack.isEmpty()) {
        const double now = m_moveClock.elapsed() / 1000.0;
        QSet<const Player*> standing;
        QMap<int, QList<Player*>> onCoin;
        for (Player *player : m_players) {
            if (player->getOwnedTerritories().isEmpty() && player->getCities().isEmpty()) continue;   // out of the game
            const int income = player->calculateIncome(this);
            const int coin = qBound(m_incomeTrack.firstKey(), qRound(income / 5.0) * 5, m_incomeTrack.lastKey());
            onCoin[coin] << player;
        }
        for (auto it = onCoin.cbegin(); it != onCoin.cend(); ++it) {
            const QPointF at = m_incomeTrack.value(it.key(), m_incomeTrack.first());
            const QList<Player*> &here = it.value();
            for (int k = 0; k < here.size(); ++k) {
                const QPointF offset((k - (here.size() - 1) / 2.0) * INCOME_FLAG_GAP, 0.0);
                const QPointF target = at + offset;
                const Player *player = here[k];

                // When the income changes, the standard slides along the track to its new coin.
                QPointF pos = target;
                const auto shown = m_incomeShown.constFind(player);
                auto slide = m_incomeSlides.find(player);
                if (shown != m_incomeShown.constEnd() && QLineF(shown.value(), target).length() > 1.0
                    && (slide == m_incomeSlides.end() || QLineF(slide->to, target).length() > 1.0)) {
                    const double distance = QLineF(shown.value(), target).length();
                    slide = m_incomeSlides.insert(player, IncomeSlide{shown.value(), target, now,
                                                                      qBound(INCOME_SLIDE_MIN, distance / INCOME_SLIDE_SPEED, INCOME_SLIDE_MAX)});
                }
                if (slide != m_incomeSlides.end()) {
                    const double t = qBound(0.0, (now - slide->startTime) / slide->duration, 1.0);
                    const double e = t * t * (3.0 - 2.0 * t);   // ease in and out
                    pos = slide->from + (slide->to - slide->from) * e;
                    if (t >= 1.0) m_incomeSlides.erase(slide);
                }
                m_incomeShown.insert(player, pos);
                standing.insert(player);

                queueVoxel(VoxelPieceKind::IncomeMarker, pos, INCOME_FLAG_SIZE, here[k]);
                m_voxelQueue.last().teamColor = VoxelPieces::vividTeamColor(here[k]->getId());   // deep colours stand out on the coins
            }
        }
        // Forget players out of the game (or a new game).
        for (auto it = m_incomeShown.begin(); it != m_incomeShown.end();) {
            if (!standing.contains(it.key())) {
                m_incomeSlides.remove(it.key());
                it = m_incomeShown.erase(it);
            } else {
                ++it;
            }
        }
        if (!m_incomeSlides.isEmpty() && !m_moveTimer.isActive()) m_moveTimer.start();
    }

    if (!m_iconShader || !m_cityIconTexture || !m_fortifiedCityIconTexture) {
        return;
    }

    // Collect all cities and their positions
    struct CityInfo {
        QPointF centroid;
        bool isFortified;
        bool isMarkedForDestruction;
        float scale;  // Scale factor based on territory area
        Player *owner;  // Player who owns this city
    };
    QList<CityInfo> cities;

    // Calculate average area for scaling reference
    const float referenceArea = 50000.0f;  // Approximate average territory area

    for (Player *player : m_players) {
        for (Building *building : player->getAllBuildings()) {
            if (building->getType() == Building::Type::City) {
                QString territoryName = building->getTerritoryName();
                Territory territory = m_graph->getTerritory(territoryName);
                if (!territory.name.isEmpty()) {
                    CityInfo info;
                    info.centroid = cityAnchor(territory);   // on the map's printed city dot
                    // Check if city is fortified and/or marked for destruction
                    City *city = dynamic_cast<City*>(building);
                    info.isFortified = (city && city->isFortified());
                    info.isMarkedForDestruction = (city && city->isMarkedForDestruction());
                    // Scale based on sqrt of area ratio (clamped to reasonable range)
                    float areaRatio = static_cast<float>(territory.area) / referenceArea;
                    info.scale = CITY_SCALE * qBound(0.75f, qSqrt(areaRatio), 2.0f);
                    info.owner = player;  // Track the owner
                    cities.append(info);
                }
            }
        }
    }

    if (cities.isEmpty()) {
        return;
    }

    // Enable alpha blending
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

    m_iconShader->bind();

    // Convert map coordinates to normalized device coordinates
    // Map coords: (0,0) top-left to (mapWidth, mapHeight) bottom-right
    // NDC: (-1,-1) bottom-left to (1,1) top-right

    // Render each city
    for (const CityInfo &city : cities) {
        // Scale icon size based on territory area
        float scaledIconSize = m_iconSize * city.scale;

        if (voxels) {
            VoxelPieceKind kind = city.isMarkedForDestruction ? VoxelPieceKind::BurningCity
                                : city.isFortified            ? VoxelPieceKind::WalledCity
                                                              : VoxelPieceKind::City;
            queueVoxel(kind, city.centroid, scaledIconSize, city.owner);
            continue;
        }

        float halfIconW = scaledIconSize / 2.0f;
        float halfIconH = scaledIconSize / 2.0f;

        // Convert centroid to NDC
        float ndcX = (city.centroid.x() / m_mapSize.width()) * 2.0f - 1.0f;
        float ndcY = 1.0f - (city.centroid.y() / m_mapSize.height()) * 2.0f;  // Flip Y

        // Icon half-size in NDC
        float halfW = (halfIconW / m_mapSize.width()) * 2.0f;
        float halfH = (halfIconH / m_mapSize.height()) * 2.0f;

        // Create quad vertices for this icon
        float vertices[] = {
            // Position              // TexCoord
            ndcX - halfW, ndcY + halfH,  0.0f, 1.0f,   // Top-left
            ndcX + halfW, ndcY + halfH,  1.0f, 1.0f,   // Top-right
            ndcX + halfW, ndcY - halfH,  1.0f, 0.0f,   // Bottom-right
            ndcX - halfW, ndcY - halfH,  0.0f, 0.0f,   // Bottom-left
        };

        // Upload vertices
        m_iconVao.bind();
        m_iconVbo.bind();
        m_iconVbo.allocate(vertices, sizeof(vertices));

        // Setup vertex attributes
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), nullptr);
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                              reinterpret_cast<void*>(2 * sizeof(float)));

        // Bind appropriate texture (burning > fortified > regular)
        glActiveTexture(GL_TEXTURE0);
        if (city.isMarkedForDestruction && m_burningCityIconTexture) {
            m_burningCityIconTexture->bind();
        } else if (city.isFortified) {
            m_fortifiedCityIconTexture->bind();
        } else {
            m_cityIconTexture->bind();
        }
        m_iconShader->setUniformValue("iconTexture", 0);

        // Set brightness based on whether it's this player's turn
        float brightness = (city.owner && city.owner->isMyTurn()) ? 1.0f : 0.65f;
        m_iconShader->setUniformValue("brightness", brightness);

        // Draw the icon quad
        glDrawArrays(GL_TRIANGLE_FAN, 0, 4);

        // Cleanup
        if (city.isFortified) {
            m_fortifiedCityIconTexture->release();
        } else {
            m_cityIconTexture->release();
        }
        m_iconVbo.release();
        m_iconVao.release();
    }

    // Where each galley stands (by serial number), for the pieces aboard to stand on its deck:
    // its base on the map, the size of one of its voxels in map pixels, and its heading.
    struct GalleyDeck {
        QPointF base;
        float voxel;
        float yawDegrees;
    };
    QHash<QString, GalleyDeck> galleyDecks;

    // === Render Galleys ===
    if (m_galleyIconTextures[0]) {
        // Helper to convert player ID to color index
        auto playerToColorIndex = [](QChar playerId) -> int {
            // Must match Player::getColorForPlayer() mapping
            switch (playerId.toLatin1()) {
                case 'A': return 0;  // red
                case 'B': return 2;  // green
                case 'C': return 1;  // blue
                case 'D': return 3;  // yellow
                case 'E': return 5;  // black
                case 'F': return 4;  // orange
                default:  return 0;
            }
        };

        // First pass: compute base position for each galley
        struct GalleyRenderInfo {
            GalleyPiece *galley;
            QPointF basePos;
            float scale;
            int playerIndex;  // For texture selection
            Player *owner;  // Player who owns this galley
        };
        QList<GalleyRenderInfo> galleyInfos;

        for (Player *player : m_players) {
            int playerIdx = playerToColorIndex(player->getId());
            for (GalleyPiece *galley : player->getGalleys()) {
                QString territoryName = galley->getTerritoryName();
                Territory territory = m_graph->getTerritory(territoryName);
                if (territory.name.isEmpty()) continue;

                QPointF basePos;
                if (galley->isBeached() && galley->hasLastSeaZone()) {
                    // Use hasBeachPosition to check if position exists (getBeachPosition returns (0,0) if not found, which isn't null)
                    if (m_graph->hasBeachPosition(territoryName, galley->getLastSeaZone())) {
                        basePos = m_graph->getBeachPosition(territoryName, galley->getLastSeaZone());
                    } else {
                        basePos = territory.centroid;
                    }
                } else {
                    basePos = territory.centroid;
                }

                float areaRatio = static_cast<float>(territory.area) / referenceArea;
                // Galleys carry the troops, so draw them well above the size of other pieces.
                constexpr float GALLEY_SCALE = 1.8f;
                float scale = GALLEY_SCALE * qBound(0.75f, qSqrt(areaRatio), 2.0f);

                galleyInfos.append({galley, basePos, scale, playerIdx, player});
            }
        }

        // Second pass: group galleys by similar positions (within 50 pixels)
        const float proximityThreshold = 50.0f;
        QMap<QString, QList<int>> positionGroups;  // Key is "x|y" rounded, value is indices

        for (int i = 0; i < galleyInfos.size(); ++i) {
            // Round position to grid for grouping
            int gridX = static_cast<int>(galleyInfos[i].basePos.x() / proximityThreshold);
            int gridY = static_cast<int>(galleyInfos[i].basePos.y() / proximityThreshold);
            QString gridKey = QString("%1|%2").arg(gridX).arg(gridY);
            positionGroups[gridKey].append(i);
        }

        // Third pass: render with offsets for overlapping galleys
        QSet<const GamePiece*> galleysShown;
        for (auto it = positionGroups.begin(); it != positionGroups.end(); ++it) {
            const QList<int> &indices = it.value();
            int groupSize = indices.size();

            for (int j = 0; j < groupSize; ++j) {
                const GalleyRenderInfo &info = galleyInfos[indices[j]];
                QPointF galleyPos = info.basePos;

                float scaledIconSize = m_iconSize * info.scale;
                float halfIconW = scaledIconSize / 2.0f;
                float halfIconH = scaledIconSize / 2.0f;

                // Apply offset for multiple galleys at similar positions
                if (groupSize > 1) {
                    float offsetSpacing = scaledIconSize * 0.7f;
                    float totalWidth = offsetSpacing * (groupSize - 1);
                    float startOffset = -totalWidth / 2.0f;
                    galleyPos.setX(galleyPos.x() + startOffset + j * offsetSpacing);
                    galleyPos.setY(galleyPos.y() + (j % 2 == 0 ? -8 : 8));
                }

                // A galley whose spot has changed sails there rather than jumping.
                float galleyYaw = VoxelPieces::yawDegrees(VoxelPieceKind::Galley);
                sailGalley(info.galley, &galleyPos, &galleyYaw);
                galleysShown.insert(info.galley);

                if (voxels) {
                    // Stand the hull a little below the icon centre so the sail lands where the icon was.
                    galleyDecks.insert(info.galley->getSerialNumber(),
                                       {galleyPos + QPointF(0.0, scaledIconSize * 0.15f),
                                        scaledIconSize / VoxelPieceRenderer::unitsPerIcon(VoxelPieceKind::Galley),
                                        galleyYaw});
                    queueVoxel(VoxelPieceKind::Galley, galleyPos + QPointF(0.0, scaledIconSize * 0.15f),
                               scaledIconSize, info.owner, info.galley, galleyYaw);
                    continue;
                }

                // Convert position to NDC
                float ndcX = (galleyPos.x() / m_mapSize.width()) * 2.0f - 1.0f;
                float ndcY = 1.0f - (galleyPos.y() / m_mapSize.height()) * 2.0f;

                float halfW = (halfIconW / m_mapSize.width()) * 2.0f;
                float halfH = (halfIconH / m_mapSize.height()) * 2.0f;

                float vertices[] = {
                    ndcX - halfW, ndcY + halfH,  0.0f, 1.0f,
                    ndcX + halfW, ndcY + halfH,  1.0f, 1.0f,
                    ndcX + halfW, ndcY - halfH,  1.0f, 0.0f,
                    ndcX - halfW, ndcY - halfH,  0.0f, 0.0f,
                };

                m_iconVao.bind();
                m_iconVbo.bind();
                m_iconVbo.allocate(vertices, sizeof(vertices));

                glEnableVertexAttribArray(0);
                glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), nullptr);
                glEnableVertexAttribArray(1);
                glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                                      reinterpret_cast<void*>(2 * sizeof(float)));

                glActiveTexture(GL_TEXTURE0);
                int texIdx = qBound(0, info.playerIndex, NUM_PLAYER_COLORS - 1);
                m_galleyIconTextures[texIdx]->bind();
                m_iconShader->setUniformValue("iconTexture", 0);

                // Set brightness based on whether it's this player's turn
                float brightness = (info.owner && info.owner->isMyTurn()) ? 1.0f : 0.65f;
                m_iconShader->setUniformValue("brightness", brightness);

                glDrawArrays(GL_TRIANGLE_FAN, 0, 4);

                m_galleyIconTextures[texIdx]->release();
                m_iconVbo.release();
                m_iconVao.release();
            }
        }

        // Forget galleys no longer on the map (sunk, or a new game).
        for (auto it = m_galleyShownPos.begin(); it != m_galleyShownPos.end();) {
            if (!galleysShown.contains(it.key())) {
                m_galleySails.remove(it.key());
                it = m_galleyShownPos.erase(it);
            } else {
                ++it;
            }
        }
        if (!m_galleySails.isEmpty() && !m_moveTimer.isActive()) m_moveTimer.start();
    }

    // === Render Units (Caesars, Generals, Infantry, Cavalry, Catapults) with Poisson disc distribution ===
    // Check if at least some unit textures are loaded
    if (m_unitIconTextures[0][0]) {
        // Unit types for texture selection (must match array indices)
        // 0=Caesar, 1=General, 2=Infantry, 3=Cavalry, 4=Catapult
        struct UnitInfo {
            GamePiece *piece;
            int unitType;      // Index into m_unitIconTextures first dimension
            int playerIndex;   // Index into m_unitIconTextures second dimension
            Player *owner;     // Player who owns this unit
        };
        QMap<QString, QList<UnitInfo>> unitsByTerritory;
        QMap<QString, QList<UnitInfo>> aboard;   // pieces on a galley, by its serial number

        // Helper to convert player ID to color index
        auto playerToColorIndex = [](QChar playerId) -> int {
            // Must match Player::getColorForPlayer() mapping
            switch (playerId.toLatin1()) {
                case 'A': return 0;  // red
                case 'B': return 2;  // green
                case 'C': return 1;  // blue
                case 'D': return 3;  // yellow
                case 'E': return 5;  // black
                case 'F': return 4;  // orange
                default:  return 0;
            }
        };

        for (Player *player : m_players) {
            int colorIdx = playerToColorIndex(player->getId());

            // Collect caesars
            for (CaesarPiece *caesar : player->getCaesars()) {
                if (caesar->isOnGalley()) {
                    aboard[caesar->getOnGalley()].append({caesar, 0, colorIdx, player});
                    continue;
                }
                QString territory = caesar->getTerritoryName();
                if (!territory.isEmpty()) {
                    unitsByTerritory[territory].append({caesar, 0, colorIdx, player});
                }
            }
            // Collect generals
            for (GeneralPiece *general : player->getGenerals()) {
                if (general->isOnGalley()) {
                    aboard[general->getOnGalley()].append({general, 1, colorIdx, player});
                    continue;
                }
                QString territory = general->getTerritoryName();
                if (!territory.isEmpty()) {
                    unitsByTerritory[territory].append({general, 1, colorIdx, player});
                }
            }
            // Collect infantry
            for (InfantryPiece *infantry : player->getInfantry()) {
                if (infantry->isOnGalley()) {
                    aboard[infantry->getOnGalley()].append({infantry, 2, colorIdx, player});
                    continue;
                }
                QString territory = infantry->getTerritoryName();
                if (!territory.isEmpty()) {
                    unitsByTerritory[territory].append({infantry, 2, colorIdx, player});
                }
            }
            // Collect cavalry
            for (CavalryPiece *cavalry : player->getCavalry()) {
                if (cavalry->isOnGalley()) {
                    aboard[cavalry->getOnGalley()].append({cavalry, 3, colorIdx, player});
                    continue;
                }
                QString territory = cavalry->getTerritoryName();
                if (!territory.isEmpty()) {
                    unitsByTerritory[territory].append({cavalry, 3, colorIdx, player});
                }
            }
            // Collect catapults
            for (CatapultPiece *catapult : player->getCatapults()) {
                if (catapult->isOnGalley()) {
                    aboard[catapult->getOnGalley()].append({catapult, 4, colorIdx, player});
                    continue;
                }
                QString territory = catapult->getTerritoryName();
                if (!territory.isEmpty()) {
                    unitsByTerritory[territory].append({catapult, 4, colorIdx, player});
                }
            }
        }

        // Work out where every unit stands and faces before drawing any, so pieces that
        // have just changed territory can be found and walked there together.
        struct UnitDraw {
            UnitInfo unit;
            QString territory;
            QPointF pos;     // its spot in its territory
            float size;      // icon size, map pixels
            float facing;    // degrees, NaN = the usual turn
            float lift = 0.0f;   // map pixels above the ground (on a galley's deck)
            bool disputed = false;   // its territory holds more than one player's pieces
        };
        QVector<UnitDraw> draws;
        m_anyDisputed = false;
        for (auto it = unitsByTerritory.begin(); it != unitsByTerritory.end(); ++it) {
            const QString &territoryName = it.key();
            const QList<UnitInfo> &units = it.value();

            Territory territory = m_graph->getTerritory(territoryName);
            if (territory.name.isEmpty()) continue;

            // Scale icon size slightly based on territory area, but keep spacing consistent
            float areaRatio = static_cast<float>(territory.area) / referenceArea;
            float scale = qBound(0.85f, qSqrt(areaRatio), 1.5f);  // Reduced scaling range
            float scaledIconSize = m_iconSize * scale;

            // Check if there's a city in this territory
            QPointF cityPos;
            float cityExclusionRadius = 0.0f;
            for (Player *player : m_players) {
                City *city = player->getCityAtTerritory(territoryName);
                if (city) {
                    // City found - it stands on the printed city dot; keep units clear of it
                    cityPos = cityAnchor(territory);
                    // Keep units clear of the city as it is drawn (same scale as the city pass above)
                    float cityScale = CITY_SCALE * qBound(0.75f, qSqrt(areaRatio), 2.0f);
                    cityExclusionRadius = (m_iconSize * cityScale) * 0.6f;
                    break;
                }
            }

            // Spread the units evenly over the whole territory (one position per unit)
            QList<QPointF> positions = spreadPositions(territory, units.size(), cityPos,
                                                       cityExclusionRadius, scaledIconSize);

            // Opposing armies in one territory face off: the attackers stand on the side
            // they came in from, backs to that territory, facing the defenders opposite.
            QVector<float> facing(units.size(), std::numeric_limits<float>::quiet_NaN());
            if (voxels) {
                QVector<GamePiece*> pieces;
                QVector<Player*> owners;
                for (const UnitInfo &u : units) {
                    pieces << u.piece;
                    owners << u.owner;
                }
                arrangeBattle(territory, pieces, owners, positions, facing);
            }

            // A territory held by more than one player is in dispute: its pieces jump.
            bool disputed = false;
            for (const UnitInfo &u : units) disputed = disputed || u.owner != units.first().owner;
            m_anyDisputed = m_anyDisputed || disputed;

            for (int i = 0; i < units.size() && i < positions.size(); ++i) {
                // Type-specific scaling: Caesar/General 20% smaller (0.8x), troops 20% larger (1.2x)
                float typeScale = 1.0f;
                if (units[i].unitType == 0 || units[i].unitType == 1) {
                    typeScale = 0.8f;
                } else if (units[i].unitType >= 2 && units[i].unitType <= 4) {
                    typeScale = 1.2f;
                }
                draws.push_back({units[i], territoryName, positions[i], scaledIconSize * typeScale, facing[i], 0.0f, disputed});
            }
        }

        // Pieces aboard a galley stand on its deck, shrunk to fit: small figures in a row
        // along the keel either side of the mast, facing the bow. (Voxel pieces only.)
        if (voxels) {
            static const VoxelPieceKind aboardKinds[NUM_UNIT_TYPES] = {
                VoxelPieceKind::Caesar, VoxelPieceKind::Centurion, VoxelPieceKind::Legionary,
                VoxelPieceKind::Eques, VoxelPieceKind::Onager,
            };
            // Places along the keel and across the deck, galley voxels from its middle.
            static const QPointF deckPlaces[] = {
                {-9.5, 0}, {9.0, 0}, {-6.0, 0}, {5.5, 0}, {-2.8, 0}, {2.6, 0},
                {-8.0, 1.7}, {7.5, -1.7}, {-4.5, -1.7}, {4.0, 1.7}, {-8.0, -1.7}, {7.5, 1.7},
            };
            const int placeCount = static_cast<int>(sizeof(deckPlaces) / sizeof(deckPlaces[0]));
            for (auto it = aboard.cbegin(); it != aboard.cend(); ++it) {
                const auto deck = galleyDecks.constFind(it.key());
                if (deck == galleyDecks.constEnd()) continue;   // the galley is not on the map
                const float a = qDegreesToRadians(deck->yawDegrees);
                const QPointF forward(std::sin(a), std::cos(a)), left(std::cos(a), -std::sin(a));
                const QList<UnitInfo> &riders = it.value();
                for (int k = 0; k < riders.size(); ++k) {
                    const QPointF place = deckPlaces[k % placeCount];
                    const QPointF onDeck = deck->base + (forward * place.x() + left * place.y()) * deck->voxel;
                    const VoxelPieceKind kind = aboardKinds[qBound(0, riders[k].unitType, NUM_UNIT_TYPES - 1)];
                    const float size = VoxelPieceRenderer::unitsPerIcon(kind) * DECK_PIECE_SCALE * deck->voxel;
                    UnitDraw d{riders[k], QStringLiteral("galley:") + it.key(),
                               onDeck - QPointF(0.0, size * 0.25f),   // drawn with its feet 0.25 size below
                               size, deck->yawDegrees};
                    d.lift = DECK_HEIGHT * deck->voxel;
                    draws.push_back(d);
                }
            }
        }

        // Pieces that have just changed territory walk there: they gather round their
        // leader, march as a group, then spread out to their spots.
        QVector<PieceSpot> spots;
        spots.reserve(draws.size());
        for (const UnitDraw &d : draws) {
            spots.push_back({d.unit.piece, d.unit.owner, d.territory, d.pos, d.size,
                             d.unit.unitType == 0 || d.unit.unitType == 1, d.lift,
                             d.territory.startsWith(QLatin1String("galley:"))});
        }
        updatePieceMoves(spots);

        // Draw each unit where it stands (or has walked to so far)
        for (const UnitDraw &d : draws) {
            {
                const UnitInfo &unit = d.unit;
                QPointF unitPos = d.pos;
                float facingNow = d.facing;
                float sizeNow = d.size;
                float liftNow = d.lift;
                const bool walking = movingPiece(unit.piece, &unitPos, &facingNow, &sizeNow, &liftNow);

                // Pieces in a disputed territory jump about to draw the eye to it. Each has its
                // own rhythm, every hop its own height, and each hop goes at an angle: off to a
                // new spot near home, twisting as it goes. All of it hashed from the piece and
                // the hop's number, so it is chaotic but steady from frame to frame.
                float hop = 0.0f;
                float twist = 0.0f;
                float brandish = -1.0f;   // and they wave their arms at the enemy
                if (d.disputed && !walking) {
                    const quint64 seed = static_cast<quint64>(reinterpret_cast<quintptr>(unit.piece));
                    auto rnd = [seed](qint64 n, quint64 k) {   // 0..1
                        quint64 h = seed * 0x9E3779B97F4A7C15ull ^ static_cast<quint64>(n) * 0xBF58476D1CE4E5B9ull
                                    ^ k * 0x94D049BB133111EBull;
                        h ^= h >> 31; h *= 0xD6E8FEB86659FD93ull; h ^= h >> 32;
                        return static_cast<double>(h & 0xFFFFFF) / 0x1000000;
                    };
                    const double period = DISPUTE_HOP_PERIOD_MIN + (DISPUTE_HOP_PERIOD_MAX - DISPUTE_HOP_PERIOD_MIN) * rnd(-1, 0);
                    const double s = m_moveClock.elapsed() / 1000.0 / period + rnd(-1, 1);
                    const qint64 n = static_cast<qint64>(std::floor(s));
                    const double u = s - n;   // 0..1 through this hop
                    const double height = DISPUTE_HOP_HEIGHT * sizeNow * (0.5 + rnd(n, 2));
                    hop = static_cast<float>(height * 4.0 * u * (1.0 - u));   // up and down again
                    auto landing = [&](qint64 k) {   // where hop k lands, about the piece's spot
                        const double a = 2.0 * M_PI * rnd(k, 3);
                        const double r = DISPUTE_HOP_WANDER * sizeNow * std::sqrt(rnd(k, 4));
                        return QPointF(r * std::cos(a), r * std::sin(a));
                    };
                    const QPointF from = landing(n), to = landing(n + 1);
                    unitPos += from + (to - from) * u;
                    auto turn = [&](qint64 k) { return DISPUTE_HOP_TWIST * (2.0 * rnd(k, 5) - 1.0); };
                    twist = static_cast<float>(turn(n) + (turn(n + 1) - turn(n)) * u);
                    brandish = static_cast<float>(m_moveClock.elapsed() / 1000.0 + 10.0 * rnd(-1, 6));
                }

                // Get the player-colored texture for this unit
                QOpenGLTexture *texture = m_unitIconTextures[unit.unitType][unit.playerIndex];
                if (!texture) continue;
                const float finalIconSize = sizeNow;

                if (voxels) {
                    // Unit type order matches m_unitIconTextures: Caesar, General, Infantry, Cavalry, Catapult
                    static const VoxelPieceKind unitKinds[NUM_UNIT_TYPES] = {
                        VoxelPieceKind::Caesar, VoxelPieceKind::Centurion, VoxelPieceKind::Legionary,
                        VoxelPieceKind::Eques, VoxelPieceKind::Onager,
                    };
                    const VoxelPieceKind kind = unitKinds[qBound(0, unit.unitType, NUM_UNIT_TYPES - 1)];
                    if (twist != 0.0f)   // a jumping piece twists about its facing
                        facingNow = (std::isnan(facingNow) ? VoxelPieces::yawDegrees(kind) : facingNow) + twist;
                    // The icon is centred on the point; a figure stands on it, so move its feet
                    // down a little to keep the body where the icon was.
                    queueVoxel(kind,
                               unitPos + QPointF(0.0, finalIconSize * 0.25f), finalIconSize, unit.owner, unit.piece,
                               facingNow, liftNow, hop, brandish);
                    continue;
                }

                unitPos.ry() -= hop;   // flat icons jump straight up the screen
                float halfIconW = finalIconSize / 2.0f;
                float halfIconH = finalIconSize / 2.0f;

                // Convert position to NDC
                float ndcX = (unitPos.x() / m_mapSize.width()) * 2.0f - 1.0f;
                float ndcY = 1.0f - (unitPos.y() / m_mapSize.height()) * 2.0f;

                float halfW = (halfIconW / m_mapSize.width()) * 2.0f;
                float halfH = (halfIconH / m_mapSize.height()) * 2.0f;

                float vertices[] = {
                    ndcX - halfW, ndcY + halfH,  0.0f, 1.0f,
                    ndcX + halfW, ndcY + halfH,  1.0f, 1.0f,
                    ndcX + halfW, ndcY - halfH,  1.0f, 0.0f,
                    ndcX - halfW, ndcY - halfH,  0.0f, 0.0f,
                };

                m_iconVao.bind();
                m_iconVbo.bind();
                m_iconVbo.allocate(vertices, sizeof(vertices));

                glEnableVertexAttribArray(0);
                glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), nullptr);
                glEnableVertexAttribArray(1);
                glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                                      reinterpret_cast<void*>(2 * sizeof(float)));

                glActiveTexture(GL_TEXTURE0);
                texture->bind();
                m_iconShader->setUniformValue("iconTexture", 0);

                // Set brightness based on whether it's this player's turn
                float brightness = (unit.owner && unit.owner->isMyTurn()) ? 1.0f : 0.65f;
                m_iconShader->setUniformValue("brightness", brightness);

                glDrawArrays(GL_TRIANGLE_FAN, 0, 4);

                texture->release();
                m_iconVbo.release();
                m_iconVao.release();
            }
        }
    }

    m_iconShader->release();
    glDisable(GL_BLEND);
}

void GameMapWidget::resizeGL(int w, int h)
{
    Q_UNUSED(w);
    Q_UNUSED(h);

    // Position menu bar at top
    if (m_menuBar) {
        m_menuBar->setGeometry(0, 0, width(), m_menuBar->sizeHint().height());
        m_menuBar->raise();  // Ensure it's on top
        m_menuBar->show();
    }

    // Get actual pixel dimensions (for Retina displays)
    m_windowPixelSize = QSize(width() * devicePixelRatio(), height() * devicePixelRatio());

    // Account for menu bar
    int menuHeight = m_menuBar ? m_menuBar->height() * devicePixelRatio() : 0;
    m_windowPixelSize.setHeight(m_windowPixelSize.height() - menuHeight);

    if (m_mapSize.isEmpty()) {
        m_aspectScaleX = 1.0f;
        m_aspectScaleY = 1.0f;
        return;
    }

    // Calculate aspect ratio correction factors
    float mapAspect = static_cast<float>(m_mapSize.width()) / m_mapSize.height();
    float windowAspect = static_cast<float>(m_windowPixelSize.width()) / m_windowPixelSize.height();

    if (windowAspect > mapAspect) {
        m_aspectScaleX = mapAspect / windowAspect;
        m_aspectScaleY = 1.0f;
    } else {
        m_aspectScaleX = 1.0f;
        m_aspectScaleY = windowAspect / mapAspect;
    }

    updateMvpMatrix();
    update();
}

void GameMapWidget::paintGL()
{
    if (!m_shaderProgram || !m_screenShader || !m_mapTexture || !m_indexTexture || !m_ownershipTexture || !m_fbo) {
        // Fallback: clear to background color if resources not ready
        glViewport(0, 0, m_windowPixelSize.width(), m_windowPixelSize.height());
        glClear(GL_COLOR_BUFFER_BIT);
        return;
    }

    // ========================================================================
    // PASS 1: Render map to framebuffer (at full map resolution)
    // ========================================================================
    m_fbo->bind();
    glViewport(0, 0, m_mapSize.width(), m_mapSize.height());
    glClear(GL_COLOR_BUFFER_BIT);

    m_shaderProgram->bind();

    // Use identity matrix for FBO pass - we're rendering the full map
    QMatrix4x4 identityMatrix;
    m_shaderProgram->setUniformValue("mvp", identityMatrix);
    m_shaderProgram->setUniformValue("highlightedTerritory", m_hoveredTerritoryId);
    m_shaderProgram->setUniformValue("selectedTerritory", m_highlightedTerritoryId);
    m_shaderProgram->setUniformValue("borderRadius", m_borderRadius);
    m_shaderProgram->setUniformValue("mapSize", QVector2D(m_mapSize.width(), m_mapSize.height()));

    // Heat map mode: map enum to LUT column
    // Column 0 = ownership (reserved), 1 = reachability, 2 = max force, 3 = enemy threat,
    // 4 = enemy threat 2-turn, 5 = risk level, 6 = max force 2-turn
    int heatMapColumn = 0;
    switch (m_heatMapMode) {
        case HeatMapMode::None: heatMapColumn = 0; break;
        case HeatMapMode::PlayerReachability: heatMapColumn = 2; break;  // Deprecated, use MaxForceProjection
        case HeatMapMode::MaxForceProjection: heatMapColumn = 2; break;
        case HeatMapMode::MaxForceProjectionTwoTurn: heatMapColumn = 6; break;
        case HeatMapMode::EnemyThreat: heatMapColumn = 3; break;
        case HeatMapMode::EnemyThreatTwoTurn: heatMapColumn = 4; break;
        case HeatMapMode::RiskLevel: heatMapColumn = 5; break;
    }
    m_shaderProgram->setUniformValue("heatMapColumn", heatMapColumn);
    m_shaderProgram->setUniformValue("lutWidth", static_cast<float>(LUT_WIDTH));

    // Bind map texture to unit 0
    glActiveTexture(GL_TEXTURE0);
    m_mapTexture->bind();
    m_shaderProgram->setUniformValue("mapTexture", 0);

    // Bind index texture to unit 1
    glActiveTexture(GL_TEXTURE1);
    m_indexTexture->bind();
    m_shaderProgram->setUniformValue("indexTexture", 1);

    // Bind ownership texture to unit 2
    glActiveTexture(GL_TEXTURE2);
    m_ownershipTexture->bind();
    m_shaderProgram->setUniformValue("ownershipTexture", 2);

    m_vao.bind();
    glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
    m_vao.release();

    // Release textures
    glActiveTexture(GL_TEXTURE2);
    m_ownershipTexture->release();
    glActiveTexture(GL_TEXTURE1);
    m_indexTexture->release();
    glActiveTexture(GL_TEXTURE0);
    m_mapTexture->release();

    m_shaderProgram->release();

    // Render roads first (under cities)
    renderRoads();

    // Render city icons on top of the map (still in FBO)
    renderCityIcons();

    m_fbo->release();

    // ========================================================================
    // PASS 2: Render FBO texture to screen (with zoom/pan transform)
    // ========================================================================
    glViewport(0, 0, m_windowPixelSize.width(), m_windowPixelSize.height());
    glClear(GL_COLOR_BUFFER_BIT);

    m_screenShader->bind();
    m_screenShader->setUniformValue("mvp", m_mvpMatrix);

    // Bind FBO texture to unit 0
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, m_fbo->texture());
    m_screenShader->setUniformValue("screenTexture", 0);

    m_vao.bind();
    glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
    m_vao.release();

    glBindTexture(GL_TEXTURE_2D, 0);
    m_screenShader->release();

    // ========================================================================
    // PASS 3: 3D voxel pieces, at screen resolution on top of the map
    // ========================================================================
    renderVoxelPieces();
}

void GameMapWidget::updateMvpMatrix()
{
    m_mvpMatrix.setToIdentity();
    m_mvpMatrix.translate(m_pan.x(), m_pan.y(), 0.0f);
    m_mvpMatrix.scale(m_zoom, m_zoom, 1.0f);
    m_mvpMatrix.scale(m_aspectScaleX, m_aspectScaleY, 1.0f);
}

QPointF GameMapWidget::widgetToNormalized(const QPointF &widgetPos) const
{
    // Account for menu bar
    int menuHeight = m_menuBar ? m_menuBar->height() : 0;
    float adjustedY = widgetPos.y() - menuHeight;
    float adjustedHeight = height() - menuHeight;

    float nx = 2.0f * widgetPos.x() / width() - 1.0f;
    float ny = 1.0f - 2.0f * adjustedY / adjustedHeight;
    return QPointF(nx, ny);
}

QPointF GameMapWidget::widgetToMapCoords(const QPointF &widgetPos) const
{
    QPointF normPos = widgetToNormalized(widgetPos);

    // Inverse of MVP transform
    float quadX = (normPos.x() - m_pan.x()) / (m_aspectScaleX * m_zoom);
    float quadY = (normPos.y() - m_pan.y()) / (m_aspectScaleY * m_zoom);

    // Convert from quad coords (-1 to 1) to texture coords (0 to 1)
    float texU = (quadX + 1.0f) / 2.0f;
    float texV = (1.0f - quadY) / 2.0f;

    // Convert to map pixel coordinates
    float mapX = texU * m_mapSize.width();
    float mapY = texV * m_mapSize.height();

    return QPointF(mapX, mapY);
}

int GameMapWidget::getTerritoryIdAt(const QPointF &widgetPos) const
{
    if (m_indexImage.isNull()) {
        return 0;
    }

    QPointF mapCoords = widgetToMapCoords(widgetPos);
    int x = qBound(0, static_cast<int>(mapCoords.x()), m_indexImage.width() - 1);
    int y = qBound(0, static_cast<int>(mapCoords.y()), m_indexImage.height() - 1);

    return m_indexImage.pixelColor(x, y).red();
}

void GameMapWidget::updateHoveredTerritory(const QPointF &widgetPos)
{
    int newTerritory = getTerritoryIdAt(widgetPos);

    if (newTerritory != m_hoveredTerritoryId) {
        m_hoveredTerritoryId = newTerritory;
        update();

        // Emit signal with territory name
        QString territoryName = m_graph->getTerritoryNameById(newTerritory);
        emit territoryHovered(territoryName);

        // Play click sound when a new territory is activated (throttled to prevent overload)
        if (newTerritory > 0 && m_clickTimer.elapsed() > 50) {
            if (m_clickSound->isPlaying()) {
                m_clickSound->stop();
            }
            m_clickSound->play();
            m_clickTimer.restart();
        }

        // Generate and set tooltip with territory information
        if (newTerritory > 0 && !territoryName.isEmpty()) {
            QString tooltip = buildTerritoryTooltip(territoryName);
            setToolTip(tooltip);
        } else {
            setToolTip("");
        }
    }
}

QString GameMapWidget::getHoveredTerritory() const
{
    return m_graph->getTerritoryNameById(m_hoveredTerritoryId);
}

bool GameMapWidget::isSeaTerritory(const QString &name) const
{
    return m_graph->isSeaTerritory(name);
}

int GameMapWidget::getTerritoryValue(const QString &name) const
{
    return m_graph->getValue(name);
}

void GameMapWidget::setPlayers(const QList<Player*> &players)
{
    m_players = players;

    // Connect to player signals for territory ownership changes
    for (Player *player : m_players) {
        connect(player, &Player::territoryClaimed, this, &GameMapWidget::updateTerritoryOwnership);
        connect(player, &Player::territoryUnclaimed, this, &GameMapWidget::updateTerritoryOwnership);
        // Update border colors when turn state changes
        connect(player, &Player::turnStarted, this, &GameMapWidget::updateTerritoryOwnership);
        connect(player, &Player::turnEnded, this, &GameMapWidget::updateTerritoryOwnership);
    }

    // Initial ownership update
    updateTerritoryOwnership();
}

QColor GameMapWidget::getPlayerColor(QChar player) const
{
    switch (player.toLatin1()) {
        case 'A': return QColor(255, 0, 0);      // Red
        case 'B': return QColor(0, 255, 0);      // Green
        case 'C': return QColor(0, 0, 255);      // Blue
        case 'D': return QColor(255, 255, 0);    // Yellow
        case 'E': return QColor(128, 128, 128);  // Gray (Black would be invisible)
        case 'F': return QColor(255, 165, 0);    // Orange
        default: return QColor(128, 128, 128);   // Gray
    }
}

void GameMapWidget::updateScores(const QMap<QChar, int> &scores)
{
    m_scores = scores;
    emit scoresChanged();
}

QMap<QChar, int> GameMapWidget::calculateScores() const
{
    QMap<QChar, int> scores;

    // Calculate scores using MapGraph territory values
    for (int i = 0; i < m_players.size(); ++i) {
        // For now, return 0 - actual calculation done in main.cpp
        // This avoids needing to include player.h here
        scores[QChar('A' + i)] = 0;
    }

    return scores;
}

void GameMapWidget::wheelEvent(QWheelEvent *event)
{
    stopViewAnimation();
    QPointF mousePos = event->position();
    QPointF normPos = widgetToNormalized(mousePos);

    QPointF mapPos((normPos.x() - m_pan.x()) / (m_aspectScaleX * m_zoom),
                   (normPos.y() - m_pan.y()) / (m_aspectScaleY * m_zoom));

    float delta = event->angleDelta().y();
    float zoomFactor = 1.0f + delta / 1200.0f;

    float newZoom = qBound(1.0f, m_zoom * zoomFactor, 20.0f);
    m_zoom = newZoom;

    // Adjust pan to keep point under mouse stationary
    m_pan.setX(normPos.x() - mapPos.x() * m_aspectScaleX * m_zoom);
    m_pan.setY(normPos.y() - mapPos.y() * m_aspectScaleY * m_zoom);

    // Clamp pan
    float maxPanX = qMax(0.0f, m_aspectScaleX * m_zoom - 1.0f);
    float maxPanY = qMax(0.0f, m_aspectScaleY * m_zoom - 1.0f);
    m_pan.setX(qBound(-maxPanX, static_cast<float>(m_pan.x()), maxPanX));
    m_pan.setY(qBound(-maxPanY, static_cast<float>(m_pan.y()), maxPanY));

    updateMvpMatrix();
    update();

    event->accept();
}

void GameMapWidget::mousePressEvent(QMouseEvent *event)
{
    if (event->button() == Qt::LeftButton) {
        stopViewAnimation();
        m_momentumTimer.stop();
        m_velocity = QPointF(0, 0);

        m_dragging = true;
        m_lastMousePos = event->position();
        m_dragTimer.start();
        setCursor(Qt::ClosedHandCursor);
        event->accept();
    } else if (event->button() == Qt::RightButton) {
        if (m_hoveredTerritoryId > 0 && m_playerInfoWidget && m_graph) {
            // Delegate to PlayerInfoWidget for context menu (single source of truth)
            QString territoryName = m_graph->getTerritoryNameById(m_hoveredTerritoryId);
            QChar currentPlayer = '\0';
            if (m_currentPlayerIndex >= 0 && m_currentPlayerIndex < m_players.size()) {
                currentPlayer = m_players[m_currentPlayerIndex]->getId();
            }
            m_playerInfoWidget->handleTerritoryRightClick(territoryName, mapToGlobal(event->pos()), currentPlayer);
        }
        event->accept();
    }
}

void GameMapWidget::mouseMoveEvent(QMouseEvent *event)
{
    if (m_dragging && (event->buttons() & Qt::LeftButton)) {
        QPointF currentPos = event->position();
        QPointF delta = currentPos - m_lastMousePos;

        // Account for menu bar
        int menuHeight = m_menuBar ? m_menuBar->height() : 0;
        float adjustedHeight = height() - menuHeight;

        float dx = 2.0f * delta.x() / width();
        float dy = -2.0f * delta.y() / adjustedHeight;

        // Calculate velocity
        qint64 elapsed = m_dragTimer.elapsed();
        if (elapsed > 0) {
            float dt = elapsed / 1000.0f;
            float alpha = 0.3f;
            m_velocity.setX(alpha * (dx / dt) + (1.0f - alpha) * m_velocity.x());
            m_velocity.setY(alpha * (dy / dt) + (1.0f - alpha) * m_velocity.y());
        }
        m_dragTimer.restart();

        // Update pan
        m_pan.setX(m_pan.x() + dx);
        m_pan.setY(m_pan.y() + dy);

        // Clamp pan
        float maxPanX = qMax(0.0f, m_aspectScaleX * m_zoom - 1.0f);
        float maxPanY = qMax(0.0f, m_aspectScaleY * m_zoom - 1.0f);
        m_pan.setX(qBound(-maxPanX, static_cast<float>(m_pan.x()), maxPanX));
        m_pan.setY(qBound(-maxPanY, static_cast<float>(m_pan.y()), maxPanY));

        m_lastMousePos = currentPos;
        updateMvpMatrix();
        update();

        event->accept();
    } else {
        updateHoveredTerritory(event->position());
    }
}

void GameMapWidget::mouseReleaseEvent(QMouseEvent *event)
{
    if (event->button() == Qt::LeftButton) {
        m_dragging = false;
        setCursor(Qt::ArrowCursor);

        // Start momentum if velocity is significant
        float speed = qSqrt(m_velocity.x() * m_velocity.x() + m_velocity.y() * m_velocity.y());
        if (speed > m_minVelocity) {
            m_dragTimer.restart();
            m_momentumTimer.start();
        }

        event->accept();
    }
}

void GameMapWidget::closeEvent(QCloseEvent *event)
{
    // Warn user about losing game progress
    QMessageBox msgBox(this);
    msgBox.setWindowTitle("Exit Game");
    msgBox.setText("Closing the map will exit the game.\n\n"
                   "All unsaved progress will be lost!\n\n"
                   "Do you want to save your game before exiting?");
    msgBox.setIconPixmap(VoxelIcons::dialogPixmap(":/images/coeIcon.png"));
    msgBox.setStandardButtons(QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel);
    msgBox.setDefaultButton(QMessageBox::Save);

    int reply = msgBox.exec();

    if (reply == QMessageBox::Save) {
        // Try to save the game
        saveGame();
        // Only exit if we're at start of turn (save would have succeeded)
        if (m_isAtStartOfTurn) {
            event->accept();
            qApp->quit();
        } else {
            // Save was blocked due to mid-turn, ask if they still want to exit
            QMessageBox confirmBox(this);
            confirmBox.setWindowTitle("Exit Without Saving");
            confirmBox.setText("Cannot save mid-turn.\n\n"
                               "Do you still want to exit and lose your progress?");
            confirmBox.setIconPixmap(VoxelIcons::dialogPixmap(":/images/coeIcon.png"));
            confirmBox.setStandardButtons(QMessageBox::Yes | QMessageBox::No);
            confirmBox.setDefaultButton(QMessageBox::No);

            if (confirmBox.exec() == QMessageBox::Yes) {
                event->accept();
                qApp->quit();
            } else {
                event->ignore();
            }
        }
    } else if (reply == QMessageBox::Discard) {
        // Exit without saving
        event->accept();
        qApp->quit();
    } else {
        // Cancel - don't close
        event->ignore();
    }
}

void GameMapWidget::onMomentumTick()
{
    float dt = m_dragTimer.elapsed() / 1000.0f;
    m_dragTimer.restart();

    m_pan.setX(m_pan.x() + m_velocity.x() * dt);
    m_pan.setY(m_pan.y() + m_velocity.y() * dt);

    float maxPanX = qMax(0.0f, m_aspectScaleX * m_zoom - 1.0f);
    float maxPanY = qMax(0.0f, m_aspectScaleY * m_zoom - 1.0f);
    m_pan.setX(qBound(-maxPanX, static_cast<float>(m_pan.x()), maxPanX));
    m_pan.setY(qBound(-maxPanY, static_cast<float>(m_pan.y()), maxPanY));

    float decay = qExp(-m_friction * dt);
    m_velocity *= decay;

    float speed = qSqrt(m_velocity.x() * m_velocity.x() + m_velocity.y() * m_velocity.y());
    bool hitBoundaryX = (m_pan.x() <= -maxPanX || m_pan.x() >= maxPanX) && maxPanX > 0;
    bool hitBoundaryY = (m_pan.y() <= -maxPanY || m_pan.y() >= maxPanY) && maxPanY > 0;

    if (speed < m_minVelocity || (hitBoundaryX && hitBoundaryY)) {
        m_momentumTimer.stop();
        m_velocity = QPointF(0, 0);
    } else {
        if (hitBoundaryX) m_velocity.setX(0);
        if (hitBoundaryY) m_velocity.setY(0);
    }

    updateMvpMatrix();
    update();
}

void GameMapWidget::resetView()
{
    stopViewAnimation();
    m_zoom = 1.0f;
    m_pan = QPointF(0, 0);
    updateMvpMatrix();
    update();
}

void GameMapWidget::animateResetView(int durationMs)
{
    animateViewTo(QPointF(0, 0), 1.0f, durationMs);
}

QPointF GameMapWidget::currentViewCenter() const
{
    // Inverse of pan = -center * aspectScale * zoom
    return QPointF(-m_pan.x() / (m_aspectScaleX * m_zoom),
                   -m_pan.y() / (m_aspectScaleY * m_zoom));
}

void GameMapWidget::applyView(const QPointF &center, float zoom)
{
    m_zoom = qBound(1.0f, zoom, 20.0f);
    m_pan.setX(-center.x() * m_aspectScaleX * m_zoom);
    m_pan.setY(-center.y() * m_aspectScaleY * m_zoom);

    float maxPanX = qMax(0.0f, m_aspectScaleX * m_zoom - 1.0f);
    float maxPanY = qMax(0.0f, m_aspectScaleY * m_zoom - 1.0f);
    m_pan.setX(qBound(-maxPanX, static_cast<float>(m_pan.x()), maxPanX));
    m_pan.setY(qBound(-maxPanY, static_cast<float>(m_pan.y()), maxPanY));

    updateMvpMatrix();
    update();
}

void GameMapWidget::animateViewTo(const QPointF &center, float zoom, int durationMs)
{
    // Start from wherever the view is right now (even mid-animation), so a new
    // combat interrupting the previous combat's zoom-out becomes a smooth pan.
    stopViewAnimation();
    m_momentumTimer.stop();
    m_velocity = QPointF(0, 0);

    m_animStartCenter = currentViewCenter();
    m_animStartZoom = m_zoom;
    m_animEndCenter = center;
    m_animEndZoom = qBound(1.0f, zoom, 20.0f);

    // When panning between two zoomed-in views, pull back in the middle of the move
    // so the player can see where the camera is going. Farther pans pull back more.
    m_animZoomDip = 0.0f;
    QPointF delta = m_animEndCenter - m_animStartCenter;
    float dist = qSqrt(delta.x() * delta.x() + delta.y() * delta.y());
    float minEndZoom = qMin(m_animStartZoom, m_animEndZoom);
    if (minEndZoom > 1.01f && dist > 0.01f) {
        float midZoom = qMax(1.0f, minEndZoom / (1.0f + 1.5f * dist));
        float midLog = 0.5f * (qLn(m_animStartZoom) + qLn(m_animEndZoom));
        m_animZoomDip = qMax(0.0f, midLog - qLn(midZoom));
        durationMs = qRound(durationMs * (1.0f + 0.5f * qMin(dist, 1.0f)));
    }

    m_viewAnimation->setDuration(qMax(1, durationMs));
    m_viewAnimation->start();
}

void GameMapWidget::stopViewAnimation()
{
    if (m_viewAnimation && m_viewAnimation->state() == QAbstractAnimation::Running) {
        m_viewAnimation->stop();
    }
}

void GameMapWidget::setHoveredTerritoryById(int territoryId)
{
    if (m_hoveredTerritoryId != territoryId) {
        m_hoveredTerritoryId = territoryId;
        update();
    }
}

void GameMapWidget::setHighlightedTerritory(const QString &territoryName)
{
    Territory territory = m_graph->getTerritory(territoryName);
    if (!territory.name.isEmpty()) {
        m_highlightedTerritoryId = territory.id;
        update();
    }
}

void GameMapWidget::clearHighlightedTerritory()
{
    m_highlightedTerritoryId = 0;
    update();
}

void GameMapWidget::zoomToTerritory(const QString &name, bool animate)
{
    Territory territory = m_graph->getTerritory(name);
    if (territory.id == 0) return;

    if (animate) {
        float u = territory.centroid.x() / m_mapSize.width();
        float v = territory.centroid.y() / m_mapSize.height();
        animateViewTo(QPointF(u * 2.0f - 1.0f, 1.0f - v * 2.0f), 3.0f, 800);
        return;
    }
    stopViewAnimation();

    // Calculate normalized position for territory centroid
    float texU = territory.centroid.x() / m_mapSize.width();
    float texV = territory.centroid.y() / m_mapSize.height();

    // Convert to quad coords
    float quadX = texU * 2.0f - 1.0f;
    float quadY = 1.0f - texV * 2.0f;

    // Set zoom and pan to center on territory
    m_zoom = 3.0f;
    m_pan.setX(-quadX * m_aspectScaleX * m_zoom);
    m_pan.setY(-quadY * m_aspectScaleY * m_zoom);

    // Clamp pan
    float maxPanX = qMax(0.0f, m_aspectScaleX * m_zoom - 1.0f);
    float maxPanY = qMax(0.0f, m_aspectScaleY * m_zoom - 1.0f);
    m_pan.setX(qBound(-maxPanX, static_cast<float>(m_pan.x()), maxPanX));
    m_pan.setY(qBound(-maxPanY, static_cast<float>(m_pan.y()), maxPanY));

    updateMvpMatrix();
    update();
}

void GameMapWidget::saveGame()
{
    QSettings settings;
    QString defaultDir = QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation);
    QString lastDir = settings.value("Game/lastSaveDirectory", defaultDir).toString();

    QString fileName = QFileDialog::getSaveFileName(this, "Save Game", lastDir, "JSON Files (*.json);;All Files (*)");
    if (fileName.isEmpty()) return;

    // Remember the directory for next time
    QFileInfo fileInfo(fileName);
    settings.setValue("Game/lastSaveDirectory", fileInfo.absolutePath());

    QJsonObject gameState;

    // Save current player index
    gameState["currentPlayerIndex"] = m_currentPlayerIndex;

    // Save all players
    QJsonArray playersArray;
    for (Player *player : m_players) {
        QJsonObject playerObj;
        playerObj["id"] = QString(player->getId());
        playerObj["wallet"] = player->getWallet();
        playerObj["homeName"] = player->getHomeProvinceName();
        playerObj["isAI"] = player->isAI();

        // Save owned territories
        QJsonArray territoriesArray;
        for (const QString &territory : player->getOwnedTerritories()) {
            territoriesArray.append(territory);
        }
        playerObj["ownedTerritories"] = territoriesArray;

        // Save Caesar
        QJsonArray caesarsArray;
        for (CaesarPiece *caesar : player->getCaesars()) {
            QJsonObject caesarObj;
            caesarObj["serialNumber"] = caesar->getSerialNumber();
            caesarObj["territory"] = caesar->getTerritoryName();
            caesarObj["movesRemaining"] = caesar->getMovesRemaining();
            caesarObj["onGalley"] = caesar->getOnGalley();

            QJsonArray legionArray;
            for (int pieceId : caesar->getLegion()) {
                legionArray.append(pieceId);
            }
            caesarObj["legion"] = legionArray;
            caesarsArray.append(caesarObj);
        }
        playerObj["caesars"] = caesarsArray;

        // Save Generals
        QJsonArray generalsArray;
        for (GeneralPiece *general : player->getGenerals()) {
            QJsonObject generalObj;
            generalObj["serialNumber"] = general->getSerialNumber();
            generalObj["number"] = general->getNumber();
            generalObj["territory"] = general->getTerritoryName();
            generalObj["movesRemaining"] = general->getMovesRemaining();
            generalObj["onGalley"] = general->getOnGalley();

            QJsonArray legionArray;
            for (int pieceId : general->getLegion()) {
                legionArray.append(pieceId);
            }
            generalObj["legion"] = legionArray;
            generalsArray.append(generalObj);
        }
        playerObj["generals"] = generalsArray;

        // Save Captured Generals
        QJsonArray capturedGeneralsArray;
        for (GeneralPiece *general : player->getCapturedGenerals()) {
            QJsonObject generalObj;
            generalObj["serialNumber"] = general->getSerialNumber();
            generalObj["originalPlayer"] = QString(general->getPlayer());
            generalObj["number"] = general->getNumber();
            generalObj["territory"] = general->getTerritoryName();
            capturedGeneralsArray.append(generalObj);
        }
        playerObj["capturedGenerals"] = capturedGeneralsArray;

        // Save Infantry
        QJsonArray infantryArray;
        for (InfantryPiece *infantry : player->getInfantry()) {
            QJsonObject infantryObj;
            infantryObj["serialNumber"] = infantry->getSerialNumber();
            infantryObj["territory"] = infantry->getTerritoryName();
            infantryObj["movesRemaining"] = infantry->getMovesRemaining();
            infantryObj["onGalley"] = infantry->getOnGalley();
            infantryArray.append(infantryObj);
        }
        playerObj["infantry"] = infantryArray;

        // Save Cavalry
        QJsonArray cavalryArray;
        for (CavalryPiece *cavalry : player->getCavalry()) {
            QJsonObject cavalryObj;
            cavalryObj["serialNumber"] = cavalry->getSerialNumber();
            cavalryObj["territory"] = cavalry->getTerritoryName();
            cavalryObj["movesRemaining"] = cavalry->getMovesRemaining();
            cavalryObj["onGalley"] = cavalry->getOnGalley();
            cavalryArray.append(cavalryObj);
        }
        playerObj["cavalry"] = cavalryArray;

        // Save Catapults
        QJsonArray catapultsArray;
        for (CatapultPiece *catapult : player->getCatapults()) {
            QJsonObject catapultObj;
            catapultObj["serialNumber"] = catapult->getSerialNumber();
            catapultObj["territory"] = catapult->getTerritoryName();
            catapultObj["movesRemaining"] = catapult->getMovesRemaining();
            catapultObj["onGalley"] = catapult->getOnGalley();
            catapultsArray.append(catapultObj);
        }
        playerObj["catapults"] = catapultsArray;

        // Save Galleys
        QJsonArray galleysArray;
        for (GalleyPiece *galley : player->getGalleys()) {
            QJsonObject galleyObj;
            galleyObj["serialNumber"] = galley->getSerialNumber();
            galleyObj["territory"] = galley->getTerritoryName();
            galleyObj["movesRemaining"] = galley->getMovesRemaining();
            galleyObj["leaderAboard"] = galley->getLeaderAboard();
            galleyObj["transportedThisTurn"] = galley->hasTransportedThisTurn();

            if (galley->hasLastSeaZone()) {
                galleyObj["lastSeaZone"] = galley->getLastSeaZone();
            }

            galleysArray.append(galleyObj);
        }
        playerObj["galleys"] = galleysArray;

        // Save Cities
        QJsonArray citiesArray;
        for (City *city : player->getCities()) {
            QJsonObject cityObj;
            cityObj["territory"] = city->getTerritoryName();
            cityObj["isFortified"] = city->isFortified();
            citiesArray.append(cityObj);
        }
        playerObj["cities"] = citiesArray;

        playersArray.append(playerObj);
    }
    gameState["players"] = playersArray;

    // Write to file
    QJsonDocument doc(gameState);
    QFile file(fileName);
    if (file.open(QIODevice::WriteOnly)) {
        file.write(doc.toJson());
        file.close();
        QMessageBox msgBox(this);
        msgBox.setWindowTitle("Game Saved");
        msgBox.setText(QString("Game saved successfully to:\n%1").arg(fileName));
        msgBox.setIconPixmap(VoxelIcons::dialogPixmap(":/images/coeIcon.png"));
        msgBox.exec();
    } else {
        QMessageBox msgBox(this);
        msgBox.setWindowTitle("Save Failed");
        msgBox.setText(QString("Failed to save game to:\n%1").arg(fileName));
        msgBox.setIconPixmap(VoxelIcons::dialogPixmap(":/images/coeIcon.png"));
        msgBox.exec();
    }
}

void GameMapWidget::loadGame()
{
    QSettings settings;
    QString defaultDir = QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation);
    QString lastDir = settings.value("Game/lastSaveDirectory", defaultDir).toString();

    QString fileName = QFileDialog::getOpenFileName(this, "Load Game", lastDir, "JSON Files (*.json);;All Files (*)");
    if (fileName.isEmpty()) return;

    // Remember the directory for next time
    QFileInfo fileInfo(fileName);
    settings.setValue("Game/lastSaveDirectory", fileInfo.absolutePath());

    QFile file(fileName);
    if (!file.open(QIODevice::ReadOnly)) {
        QMessageBox::warning(this, "Load Failed", QString("Failed to open file:\n%1").arg(fileName));
        return;
    }

    QByteArray data = file.readAll();
    file.close();

    QJsonParseError parseError;
    QJsonDocument doc = QJsonDocument::fromJson(data, &parseError);
    if (parseError.error != QJsonParseError::NoError) {
        QMessageBox::warning(this, "Load Failed", QString("Failed to parse JSON:\n%1").arg(parseError.errorString()));
        return;
    }

    QJsonObject gameState = doc.object();

    qDebug() << "=== LOADING GAME ===";
    qDebug() << "m_players.size():" << m_players.size();

    // Clear existing game state
    for (Player *player : m_players) {
        player->clearAllPiecesAndBuildings();
        player->clearAllTerritories();
    }

    // Load current player index
    m_currentPlayerIndex = gameState["currentPlayerIndex"].toInt(0);

    // Load players
    QJsonArray playersArray = gameState["players"].toArray();
    qDebug() << "playersArray.size():" << playersArray.size();

    for (int i = 0; i < playersArray.size() && i < m_players.size(); ++i) {
        QJsonObject playerObj = playersArray[i].toObject();
        Player *player = m_players[i];
        qDebug() << "Loading player" << i << "id:" << playerObj["id"].toString() << "m_player id:" << player->getId();

        player->setWallet(playerObj["wallet"].toInt(0));
        player->setIsAI(playerObj["isAI"].toBool(false));

        // Load owned territories (already cleared above)
        QJsonArray territoriesArray = playerObj["ownedTerritories"].toArray();
        for (const QJsonValue &val : territoriesArray) {
            player->claimTerritory(val.toString());
        }

        // Load Caesars
        QJsonArray caesarsArray = playerObj["caesars"].toArray();
        for (const QJsonValue &val : caesarsArray) {
            QJsonObject caesarObj = val.toObject();
            QString territory = caesarObj["territory"].toString();

            CaesarPiece *caesar = new CaesarPiece(player->getId(), territory, player);
            caesar->setMovesRemaining(caesarObj["movesRemaining"].toDouble(2));
            caesar->setOnGalley(caesarObj["onGalley"].toString());

            // Note: Legion IDs will be rebuilt after all pieces are loaded
            // since unique IDs are generated fresh on piece creation
            player->addCaesar(caesar);
            qDebug() << "  Added Caesar at" << territory << "- caesars count:" << player->getCaesarCount();
        }

        // Load Generals
        QJsonArray generalsArray = playerObj["generals"].toArray();
        for (const QJsonValue &val : generalsArray) {
            QJsonObject generalObj = val.toObject();
            QString territory = generalObj["territory"].toString();

            GeneralPiece *general = new GeneralPiece(player->getId(), territory, generalObj["number"].toInt(), player);
            general->setMovesRemaining(generalObj["movesRemaining"].toDouble(2));
            general->setOnGalley(generalObj["onGalley"].toString());

            // Note: Legion membership is not restored - troops will need to be reassigned
            player->addGeneral(general);
            qDebug() << "  Added General" << generalObj["number"].toInt() << "at" << territory;
        }
        qDebug() << "  Total generals:" << player->getGeneralCount();

        // Load Infantry
        QJsonArray infantryArray = playerObj["infantry"].toArray();
        for (const QJsonValue &val : infantryArray) {
            QJsonObject infantryObj = val.toObject();
            QString territory = infantryObj["territory"].toString();

            InfantryPiece *infantry = new InfantryPiece(player->getId(), territory, player);
            infantry->setMovesRemaining(infantryObj["movesRemaining"].toDouble(1));
            infantry->setOnGalley(infantryObj["onGalley"].toString());

            player->addInfantry(infantry);
        }
        qDebug() << "  Total infantry:" << player->getInfantryCount();

        // Load Cavalry
        QJsonArray cavalryArray = playerObj["cavalry"].toArray();
        for (const QJsonValue &val : cavalryArray) {
            QJsonObject cavalryObj = val.toObject();
            QString territory = cavalryObj["territory"].toString();

            CavalryPiece *cavalry = new CavalryPiece(player->getId(), territory, player);
            cavalry->setMovesRemaining(cavalryObj["movesRemaining"].toDouble(2));
            cavalry->setOnGalley(cavalryObj["onGalley"].toString());

            player->addCavalry(cavalry);
        }

        // Load Catapults
        QJsonArray catapultsArray = playerObj["catapults"].toArray();
        for (const QJsonValue &val : catapultsArray) {
            QJsonObject catapultObj = val.toObject();
            QString territory = catapultObj["territory"].toString();

            CatapultPiece *catapult = new CatapultPiece(player->getId(), territory, player);
            catapult->setMovesRemaining(catapultObj["movesRemaining"].toDouble(1));
            catapult->setOnGalley(catapultObj["onGalley"].toString());

            player->addCatapult(catapult);
        }

        // Load Galleys
        QJsonArray galleysArray = playerObj["galleys"].toArray();
        for (const QJsonValue &val : galleysArray) {
            QJsonObject galleyObj = val.toObject();
            QString territory = galleyObj["territory"].toString();

            GalleyPiece *galley = new GalleyPiece(player->getId(), territory, player);
            double savedMoves = galleyObj["movesRemaining"].toDouble(2);
            galley->setMovesRemaining(savedMoves);
            qDebug() << "  Loaded galley at" << territory << "with movesRemaining:" << savedMoves;
            // Note: leaderAboard is not restored since leader IDs change on load
            if (galleyObj["transportedThisTurn"].toBool()) {
                galley->setTransportedThisTurn(true);
            }
            if (galleyObj.contains("lastSeaZone")) {
                galley->setLastSeaZone(galleyObj["lastSeaZone"].toString());
            }

            player->addGalley(galley);
        }

        // Load Cities
        QJsonArray citiesArray = playerObj["cities"].toArray();
        for (const QJsonValue &val : citiesArray) {
            QJsonObject cityObj = val.toObject();
            QString territory = cityObj["territory"].toString();
            Position pos = territoryNameToPosition(territory);
            bool isFortified = cityObj["isFortified"].toBool();

            City *city = new City(player->getId(), pos, territory, isFortified, player);
            player->addCity(city);
            qDebug() << "  Added city at" << territory << "fortified:" << isFortified;
        }
        qDebug() << "  Total cities:" << player->getCityCount();
        qDebug() << "  Owned territories:" << player->getOwnedTerritories();
    }

    // Clear invalid onGalley references (old serial numbers that don't exist anymore)
    qDebug() << "Clearing invalid galley references...";
    for (Player *player : m_players) {
        for (CaesarPiece *caesar : player->getCaesars()) {
            caesar->clearGalley();
        }
        for (GeneralPiece *general : player->getGenerals()) {
            general->clearGalley();
        }
        for (InfantryPiece *infantry : player->getInfantry()) {
            infantry->clearGalley();
        }
        for (CavalryPiece *cavalry : player->getCavalry()) {
            cavalry->clearGalley();
        }
        for (CatapultPiece *catapult : player->getCatapults()) {
            catapult->clearGalley();
        }
        for (GalleyPiece *galley : player->getGalleys()) {
            galley->setLeaderAboard(0);  // Clear invalid leader reference
        }
    }

    // Rebuild galley-leader relationships and legion membership
    // Leaders in sea territories should be on galleys in the same territory
    // Troops in sea territories should be in the legion of a leader in the same territory
    qDebug() << "Rebuilding galley-leader relationships and legions...";
    for (Player *player : m_players) {
        // Check caesars
        for (CaesarPiece *caesar : player->getCaesars()) {
            QString territory = caesar->getTerritoryName();
            // Check if territory is a sea zone (starts with "Mare" or "Oceanus")
            if (territory.startsWith("Mare") || territory.startsWith("Oceanus")) {
                // Find a galley in the same territory
                for (GalleyPiece *galley : player->getGalleys()) {
                    if (galley->getTerritoryName() == territory && !galley->hasLeaderAboard()) {
                        // Establish the relationship
                        caesar->setOnGalley(galley->getSerialNumber());
                        galley->setLeaderAboard(caesar->getUniqueId());
                        qDebug() << "  Linked Caesar to galley in" << territory;
                        break;
                    }
                }

                // Add troops in the same sea territory to the caesar's legion
                caesar->clearLegion();
                for (InfantryPiece *infantry : player->getInfantry()) {
                    if (infantry->getTerritoryName() == territory) {
                        caesar->addToLegion(infantry->getUniqueId());
                        infantry->setOnGalley(caesar->getOnGalley());
                    }
                }
                for (CavalryPiece *cavalry : player->getCavalry()) {
                    if (cavalry->getTerritoryName() == territory) {
                        caesar->addToLegion(cavalry->getUniqueId());
                        cavalry->setOnGalley(caesar->getOnGalley());
                    }
                }
                for (CatapultPiece *catapult : player->getCatapults()) {
                    if (catapult->getTerritoryName() == territory) {
                        caesar->addToLegion(catapult->getUniqueId());
                        catapult->setOnGalley(caesar->getOnGalley());
                    }
                }
                qDebug() << "    Caesar's legion now has" << caesar->getLegion().size() << "troops";
            }
        }

        // Check generals
        for (GeneralPiece *general : player->getGenerals()) {
            QString territory = general->getTerritoryName();
            // Check if territory is a sea zone (starts with "Mare" or "Oceanus")
            if (territory.startsWith("Mare") || territory.startsWith("Oceanus")) {
                // Find a galley in the same territory
                for (GalleyPiece *galley : player->getGalleys()) {
                    if (galley->getTerritoryName() == territory && !galley->hasLeaderAboard()) {
                        // Establish the relationship
                        general->setOnGalley(galley->getSerialNumber());
                        galley->setLeaderAboard(general->getUniqueId());
                        qDebug() << "  Linked General" << general->getNumber() << "to galley in" << territory;
                        break;
                    }
                }

                // Add troops in the same sea territory to the general's legion
                // But only if this general is on a galley (to avoid assigning troops to multiple leaders)
                if (general->isOnGalley()) {
                    general->clearLegion();
                    for (InfantryPiece *infantry : player->getInfantry()) {
                        if (infantry->getTerritoryName() == territory && !infantry->isOnGalley()) {
                            general->addToLegion(infantry->getUniqueId());
                            infantry->setOnGalley(general->getOnGalley());
                        }
                    }
                    for (CavalryPiece *cavalry : player->getCavalry()) {
                        if (cavalry->getTerritoryName() == territory && !cavalry->isOnGalley()) {
                            general->addToLegion(cavalry->getUniqueId());
                            cavalry->setOnGalley(general->getOnGalley());
                        }
                    }
                    for (CatapultPiece *catapult : player->getCatapults()) {
                        if (catapult->getTerritoryName() == territory && !catapult->isOnGalley()) {
                            general->addToLegion(catapult->getUniqueId());
                            catapult->setOnGalley(general->getOnGalley());
                        }
                    }
                    qDebug() << "    General" << general->getNumber() << "'s legion now has" << general->getLegion().size() << "troops";
                }
            }
        }
    }

    qDebug() << "=== LOAD COMPLETE ===";

    // Update display
    if (m_playerInfoWidget) {
        m_playerInfoWidget->updateAllPlayers();
    }
    update();

    QMessageBox msgBox(this);
    msgBox.setWindowTitle("Game Loaded");
    msgBox.setText(QString("Game loaded successfully from:\n%1").arg(fileName));
    msgBox.setIconPixmap(VoxelIcons::dialogPixmap(":/images/coeIcon.png"));
    msgBox.exec();
}

void GameMapWidget::showAbout()
{
    QMessageBox msgBox(this);
    msgBox.setWindowTitle("About Conquest of the Empire");
    msgBox.setTextFormat(Qt::RichText);
    msgBox.setText("<h3>Conquest of the Empire</h3>"
                   "<p>A strategic board game of territorial conquest.</p>"
                   "<p><b>Game Features:</b></p>"
                   "<ul>"
                   "<li>6 Player support (A-F)</li>"
                   "<li>Multiple unit types: Caesar, Generals, Infantry, Cavalry, Catapults, Galleys</li>"
                   "<li>Territory control and taxation</li>"
                   "<li>Cities, roads, and fortifications</li>"
                   "<li>Combat system with general capture and ransom</li>"
                   "<li>Economic management</li>"
                   "</ul>"
                   "<p><b>How to Play:</b></p>"
                   "<ul>"
                   "<li>Right-click territories to move pieces and manage your empire</li>"
                   "<li>Right-click pieces in Player Info to see movement options</li>"
                   "<li>Collect taxes from owned territories at the end of your turn</li>"
                   "<li>Purchase new units and buildings with your wealth</li>"
                   "<li>Capture enemy generals and negotiate ransoms</li>"
                   "</ul>"
                   "<p>Developed with Qt C++ and OpenGL</p>");
    msgBox.setIconPixmap(VoxelIcons::dialogPixmap(":/images/coeIcon.png"));
    msgBox.exec();
}

// ============================================================================
// MapWidget Compatibility Methods (Grid-based API)
// ============================================================================
// These methods provide compatibility with code that expects grid-based
// MapWidget API. Since GameMapWidget uses a graph-based system with territory
// names, these methods return stub/default values.
// ============================================================================

QString GameMapWidget::getTerritoryNameAt(int row, int col) const
{
    Q_UNUSED(row);
    Q_UNUSED(col);
    // OpenGL map doesn't use grid positions - return empty string
    // Callers should use territory names directly
    return QString();
}

int GameMapWidget::getTerritoryValueAt(int row, int col) const
{
    Q_UNUSED(row);
    Q_UNUSED(col);
    // OpenGL map doesn't use grid positions
    return 0;
}

QChar GameMapWidget::getTerritoryOwnerAt(int row, int col) const
{
    Q_UNUSED(row);
    Q_UNUSED(col);
    // OpenGL map doesn't use grid positions
    return '\0';  // No owner
}

bool GameMapWidget::isSeaTerritory(int row, int col) const
{
    Q_UNUSED(row);
    Q_UNUSED(col);
    // OpenGL map doesn't use grid positions
    return false;
}

QList<Position> GameMapWidget::getAdjacentSeaTerritories(const Position &pos) const
{
    Q_UNUSED(pos);
    // OpenGL map doesn't use grid positions
    // This method is deprecated - use the territory name version instead
    return QList<Position>();
}

QList<QString> GameMapWidget::getAdjacentSeaTerritories(const QString &landTerritoryName) const
{
    if (m_graph) {
        return m_graph->getAdjacentSeaTerritories(landTerritoryName);
    }
    return QList<QString>();
}

bool GameMapWidget::hasEnemyPiecesAt(int row, int col, QChar currentPlayer) const
{
    Q_UNUSED(row);
    Q_UNUSED(col);
    Q_UNUSED(currentPlayer);
    // OpenGL map doesn't use grid positions
    return false;
}

Position GameMapWidget::territoryNameToPosition(const QString &territoryName) const
{
    Q_UNUSED(territoryName);
    // OpenGL map doesn't use grid positions
    // Return invalid position
    return Position{-1, -1};
}

void GameMapWidget::removeCityAt(int row, int col)
{
    Q_UNUSED(row);
    Q_UNUSED(col);
    // Cities are managed by Player objects in OpenGL version
    // This is a no-op for compatibility
}

void GameMapWidget::removeFortificationAt(int row, int col)
{
    Q_UNUSED(row);
    Q_UNUSED(col);
    // Fortifications are managed by Player objects in OpenGL version
    // This is a no-op for compatibility
}

QString GameMapWidget::buildTerritoryTooltip(const QString &territoryName) const
{
    if (territoryName.isEmpty()) {
        return "";
    }

    QStringList lines;

    // Territory name, ID, and value
    Territory territory = m_graph->getTerritory(territoryName);
    lines << QString("<b>%1</b> (ID: %2)").arg(territoryName).arg(territory.id);
    lines << QString("Value: %1").arg(territory.value);

    // If heat map mode is active, show heat map specific information
    if (m_heatMapMode != HeatMapMode::None && !m_players.isEmpty() &&
        m_currentPlayerIndex >= 0 && m_currentPlayerIndex < m_players.size()) {

        Player *currentPlayer = m_players[m_currentPlayerIndex];
        ReachabilityCalculator calc;

        lines << "";
        QString heatMapName;
        switch (m_heatMapMode) {
            case HeatMapMode::PlayerReachability: heatMapName = "Max Force Projection (1 Turn)"; break;  // Deprecated
            case HeatMapMode::MaxForceProjection: heatMapName = "Max Force Projection (1 Turn)"; break;
            case HeatMapMode::MaxForceProjectionTwoTurn: heatMapName = "Max Force Projection (2 Turn)"; break;
            case HeatMapMode::EnemyThreat: heatMapName = "Enemy Threat (1 Turn)"; break;
            case HeatMapMode::EnemyThreatTwoTurn: heatMapName = "Enemy Threat (2 Turn)"; break;
            case HeatMapMode::RiskLevel: heatMapName = "Risk Level"; break;
            default: heatMapName = "Unknown"; break;
        }
        lines << QString("<b><font color='#FF6600'>Heat Map: %1</font></b>").arg(heatMapName);

        switch (m_heatMapMode) {
            case HeatMapMode::PlayerReachability:
                // Deprecated - fall through to MaxForceProjection
            case HeatMapMode::MaxForceProjection: {
                // Count current fighting troops at this territory (excluding leaders)
                int currentInfantry = 0, currentCavalry = 0, currentCatapults = 0;
                QStringList currentLeaders;
                for (CaesarPiece *caesar : currentPlayer->getCaesars()) {
                    if (caesar->getTerritoryName() == territoryName) {
                        currentLeaders << "Caesar";
                    }
                }
                for (GeneralPiece *general : currentPlayer->getGenerals()) {
                    if (general->getTerritoryName() == territoryName) {
                        currentLeaders << QString("General %1").arg(general->getNumber());
                    }
                }
                for (InfantryPiece *infantry : currentPlayer->getInfantry()) {
                    if (infantry->getTerritoryName() == territoryName) currentInfantry++;
                }
                for (CavalryPiece *cavalry : currentPlayer->getCavalry()) {
                    if (cavalry->getTerritoryName() == territoryName) currentCavalry++;
                }
                for (CatapultPiece *catapult : currentPlayer->getCatapults()) {
                    if (catapult->getTerritoryName() == territoryName) currentCatapults++;
                }

                int currentTroops = currentInfantry + currentCavalry + currentCatapults;

                // Use MoveEnumerator for accurate reachability with breakdown
                MoveEnumerator enumerator;
                TurnMoveEnumeration enumeration = enumerator.enumerateAllMoves(currentPlayer, m_players, m_graph);
                QMap<QString, ReachabilityBreakdown> breakdown = enumeration.getReachabilityBreakdown();

                ReachabilityBreakdown rb = breakdown.value(territoryName);
                int maxTroops = rb.total();

                // For sea zones, also check the sea zone troop projection
                int seaZoneTroops = 0;
                if (m_graph->isSeaTerritory(territoryName)) {
                    QMap<QString, int> seaProjection = enumeration.getSeaZoneTroopProjection();
                    seaZoneTroops = seaProjection.value(territoryName, 0);
                    maxTroops = qMax(maxTroops, seaZoneTroops);
                }

                int totalGalleys = rb.galleys + rb.galleysAtSea;
                if (maxTroops > 0 || currentTroops > 0 || totalGalleys > 0) {
                    int displayMax = qMax(currentTroops, maxTroops);
                    lines << QString("<font color='#0066CC'>Max troops: %1</font>").arg(displayMax);
                    if (m_graph->isSeaTerritory(territoryName)) {
                        // Sea zone - show breakdown with galleys that can reach
                        QString galleyInfo;
                        if (rb.galleys > 0 && rb.galleysAtSea > 0) {
                            galleyInfo = QString("%1 beached + %2 at sea").arg(rb.galleys).arg(rb.galleysAtSea);
                        } else if (rb.galleys > 0) {
                            galleyInfo = QString("%1 beached").arg(rb.galleys);
                        } else if (rb.galleysAtSea > 0) {
                            galleyInfo = QString("%1 at sea").arg(rb.galleysAtSea);
                        }
                        lines << QString("  Breakdown: I:%1 C:%2 T:%3 (via %4 galley%5)")
                            .arg(rb.infantry)
                            .arg(rb.cavalry)
                            .arg(rb.catapults)
                            .arg(totalGalleys)
                            .arg(totalGalleys == 1 ? "" : "s");
                        if (!galleyInfo.isEmpty()) {
                            lines << QString("  Galleys: %1").arg(galleyInfo);
                        }
                    } else {
                        // Land territory - show troops and galleys separately
                        lines << QString("  Breakdown: I:%1 C:%2 T:%3")
                            .arg(qMax(currentInfantry, rb.infantry))
                            .arg(qMax(currentCavalry, rb.cavalry))
                            .arg(qMax(currentCatapults, rb.catapults));
                        if (totalGalleys > 0) {
                            QString galleyInfo;
                            if (rb.galleys > 0 && rb.galleysAtSea > 0) {
                                galleyInfo = QString("%1 beached + %2 at sea").arg(rb.galleys).arg(rb.galleysAtSea);
                            } else if (rb.galleys > 0) {
                                galleyInfo = QString("%1 beached").arg(rb.galleys);
                            } else {
                                galleyInfo = QString("%1 at sea").arg(rb.galleysAtSea);
                            }
                            lines << QString("  Galleys: %1").arg(galleyInfo);
                        }
                    }

                    if (currentTroops > 0) {
                        lines << QString("  Currently here: %1 (I:%2 C:%3 T:%4)")
                            .arg(currentTroops).arg(currentInfantry).arg(currentCavalry).arg(currentCatapults);
                    }
                    if (!currentLeaders.isEmpty()) {
                        lines << QString("  Leaders here: %1").arg(currentLeaders.join(", "));
                    }
                } else {
                    lines << QString("<font color='#666666'>No troops can reach</font>");
                    if (!currentLeaders.isEmpty()) {
                        lines << QString("  Leaders here: %1").arg(currentLeaders.join(", "));
                    }
                }
                break;
            }

            case HeatMapMode::MaxForceProjectionTwoTurn: {
                // Count current fighting troops at this territory (excluding leaders)
                int currentInfantry = 0, currentCavalry = 0, currentCatapults = 0;
                QStringList currentLeaders;
                for (CaesarPiece *caesar : currentPlayer->getCaesars()) {
                    if (caesar->getTerritoryName() == territoryName) {
                        currentLeaders << "Caesar";
                    }
                }
                for (GeneralPiece *general : currentPlayer->getGenerals()) {
                    if (general->getTerritoryName() == territoryName) {
                        currentLeaders << QString("General %1").arg(general->getNumber());
                    }
                }
                for (InfantryPiece *infantry : currentPlayer->getInfantry()) {
                    if (infantry->getTerritoryName() == territoryName) currentInfantry++;
                }
                for (CavalryPiece *cavalry : currentPlayer->getCavalry()) {
                    if (cavalry->getTerritoryName() == territoryName) currentCavalry++;
                }
                for (CatapultPiece *catapult : currentPlayer->getCatapults()) {
                    if (catapult->getTerritoryName() == territoryName) currentCatapults++;
                }

                int currentTroops = currentInfantry + currentCavalry + currentCatapults;

                // Use MoveEnumerator for accurate 2-turn reachability with breakdown
                MoveEnumerator enumerator;
                TwoTurnMoveEnumeration enumeration = enumerator.enumerateAllMoves2Turn(currentPlayer, m_players, m_graph);
                QMap<QString, ReachabilityBreakdown> breakdown = enumeration.getReachabilityBreakdown();

                ReachabilityBreakdown rb = breakdown.value(territoryName);
                int maxTroops = rb.total();

                // For sea zones, also check the sea zone troop projection
                int seaZoneTroops = 0;
                if (m_graph->isSeaTerritory(territoryName)) {
                    QMap<QString, int> seaProjection = enumeration.getSeaZoneTroopProjection();
                    seaZoneTroops = seaProjection.value(territoryName, 0);
                    maxTroops = qMax(maxTroops, seaZoneTroops);
                }

                int totalGalleys = rb.galleys + rb.galleysAtSea;
                if (maxTroops > 0 || currentTroops > 0 || totalGalleys > 0) {
                    int displayMax = qMax(currentTroops, maxTroops);
                    lines << QString("<font color='#0066CC'>Max troops (2 turns): %1</font>").arg(displayMax);
                    if (m_graph->isSeaTerritory(territoryName)) {
                        // Sea zone - show breakdown with galleys that can reach
                        QString galleyInfo;
                        if (rb.galleys > 0 && rb.galleysAtSea > 0) {
                            galleyInfo = QString("%1 beached + %2 at sea").arg(rb.galleys).arg(rb.galleysAtSea);
                        } else if (rb.galleys > 0) {
                            galleyInfo = QString("%1 beached").arg(rb.galleys);
                        } else if (rb.galleysAtSea > 0) {
                            galleyInfo = QString("%1 at sea").arg(rb.galleysAtSea);
                        }
                        lines << QString("  Breakdown: I:%1 C:%2 T:%3 (via %4 galley%5)")
                            .arg(rb.infantry)
                            .arg(rb.cavalry)
                            .arg(rb.catapults)
                            .arg(totalGalleys)
                            .arg(totalGalleys == 1 ? "" : "s");
                        if (!galleyInfo.isEmpty()) {
                            lines << QString("  Galleys: %1").arg(galleyInfo);
                        }
                    } else {
                        // Land territory - show troops and galleys separately
                        lines << QString("  Breakdown: I:%1 C:%2 T:%3")
                            .arg(qMax(currentInfantry, rb.infantry))
                            .arg(qMax(currentCavalry, rb.cavalry))
                            .arg(qMax(currentCatapults, rb.catapults));
                        if (totalGalleys > 0) {
                            QString galleyInfo;
                            if (rb.galleys > 0 && rb.galleysAtSea > 0) {
                                galleyInfo = QString("%1 beached + %2 at sea").arg(rb.galleys).arg(rb.galleysAtSea);
                            } else if (rb.galleys > 0) {
                                galleyInfo = QString("%1 beached").arg(rb.galleys);
                            } else {
                                galleyInfo = QString("%1 at sea").arg(rb.galleysAtSea);
                            }
                            lines << QString("  Galleys: %1").arg(galleyInfo);
                        }
                    }

                    if (currentTroops > 0) {
                        lines << QString("  Currently here: %1 (I:%2 C:%3 T:%4)")
                            .arg(currentTroops).arg(currentInfantry).arg(currentCavalry).arg(currentCatapults);
                    }
                    if (!currentLeaders.isEmpty()) {
                        lines << QString("  Leaders here: %1").arg(currentLeaders.join(", "));
                    }
                } else {
                    lines << QString("<font color='#666666'>No troops can reach in 2 turns</font>");
                    if (!currentLeaders.isEmpty()) {
                        lines << QString("  Leaders here: %1").arg(currentLeaders.join(", "));
                    }
                }
                break;
            }

            case HeatMapMode::EnemyThreat: {
                // Use MoveEnumerator for accurate threat with breakdown
                MoveEnumerator enumerator;
                int maxThreat = 0;
                int maxInfantry = 0, maxCavalry = 0, maxCatapults = 0, maxGalleys = 0;
                QStringList threatDetails;

                for (Player *player : m_players) {
                    if (player == currentPlayer) continue;

                    TurnMoveEnumeration enemyEnum = enumerator.enumerateAllMoves(player, m_players, m_graph);
                    QMap<QString, ReachabilityBreakdown> breakdown = enemyEnum.getReachabilityBreakdown();
                    ReachabilityBreakdown rb = breakdown.value(territoryName);

                    if (rb.total() > 0 || rb.galleys > 0) {
                        if (rb.total() > maxThreat) {
                            maxThreat = rb.total();
                            maxInfantry = rb.infantry;
                            maxCavalry = rb.cavalry;
                            maxCatapults = rb.catapults;
                            maxGalleys = rb.galleys;
                        }
                        threatDetails << QString("  Player %1: %2 troops (I:%3 C:%4 T:%5 G:%6)")
                            .arg(player->getId())
                            .arg(rb.total())
                            .arg(rb.infantry)
                            .arg(rb.cavalry)
                            .arg(rb.catapults)
                            .arg(rb.galleys);
                    }
                }

                if (maxThreat > 0 || maxGalleys > 0) {
                    QString threatColor = maxThreat > 6 ? "#CC0000" : maxThreat > 3 ? "#CC6600" : "#CCCC00";
                    lines << QString("<font color='%1'><b>Max enemy threat: %2</b></font>").arg(threatColor).arg(maxThreat);
                    lines << QString("  Breakdown: I:%1 C:%2 T:%3 G:%4")
                        .arg(maxInfantry).arg(maxCavalry).arg(maxCatapults).arg(maxGalleys);
                    lines << threatDetails;
                } else {
                    lines << QString("<font color='#00CC00'>No enemy threat this turn</font>");
                }
                break;
            }

            case HeatMapMode::EnemyThreatTwoTurn: {
                // Use MoveEnumerator for accurate 2-turn threat with breakdown
                MoveEnumerator enumerator;
                int maxThreat = 0;
                int maxInfantry = 0, maxCavalry = 0, maxCatapults = 0, maxGalleys = 0;
                QStringList threatDetails;

                for (Player *player : m_players) {
                    if (player == currentPlayer) continue;

                    TwoTurnMoveEnumeration enemyEnum = enumerator.enumerateAllMoves2Turn(player, m_players, m_graph);
                    QMap<QString, ReachabilityBreakdown> breakdown = enemyEnum.getReachabilityBreakdown();
                    ReachabilityBreakdown rb = breakdown.value(territoryName);

                    if (rb.total() > 0 || rb.galleys > 0) {
                        if (rb.total() > maxThreat) {
                            maxThreat = rb.total();
                            maxInfantry = rb.infantry;
                            maxCavalry = rb.cavalry;
                            maxCatapults = rb.catapults;
                            maxGalleys = rb.galleys;
                        }
                        threatDetails << QString("  Player %1: %2 troops (I:%3 C:%4 T:%5 G:%6)")
                            .arg(player->getId())
                            .arg(rb.total())
                            .arg(rb.infantry)
                            .arg(rb.cavalry)
                            .arg(rb.catapults)
                            .arg(rb.galleys);
                    }
                }

                if (maxThreat > 0 || maxGalleys > 0) {
                    QString threatColor = maxThreat > 6 ? "#CC0000" : maxThreat > 3 ? "#CC6600" : "#CCCC00";
                    lines << QString("<font color='%1'><b>Max enemy threat (2 turns): %2</b></font>").arg(threatColor).arg(maxThreat);
                    lines << QString("  Breakdown: I:%1 C:%2 T:%3 G:%4")
                        .arg(maxInfantry).arg(maxCavalry).arg(maxCatapults).arg(maxGalleys);
                    lines << threatDetails;
                } else {
                    lines << QString("<font color='#00CC00'>No enemy threat in 2 turns</font>");
                }
                break;
            }

            case HeatMapMode::RiskLevel: {
                // Use MoveEnumerator for accurate force projection
                MoveEnumerator enumerator;

                // Get our force projections (1-turn and 2-turn)
                TurnMoveEnumeration our1Turn = enumerator.enumerateAllMoves(currentPlayer, m_players, m_graph);
                TwoTurnMoveEnumeration our2Turn = enumerator.enumerateAllMoves2Turn(currentPlayer, m_players, m_graph);

                ReachabilityBreakdown our1Rb = our1Turn.getReachabilityBreakdown().value(territoryName);
                ReachabilityBreakdown our2Rb = our2Turn.getReachabilityBreakdown().value(territoryName);

                int our1TurnForce = our1Rb.total();
                int our2TurnForce = our2Rb.total();
                float ourStrength = qMax(static_cast<float>(our1TurnForce),
                                         static_cast<float>(our2TurnForce) * 0.5f);

                // Get enemy force projections
                int enemy1TurnForce = 0;
                int enemy2TurnForce = 0;
                ReachabilityBreakdown enemy1Rb, enemy2Rb;
                for (Player *player : m_players) {
                    if (player == currentPlayer) continue;

                    TurnMoveEnumeration enemy1Turn = enumerator.enumerateAllMoves(player, m_players, m_graph);
                    TwoTurnMoveEnumeration enemy2Turn = enumerator.enumerateAllMoves2Turn(player, m_players, m_graph);

                    ReachabilityBreakdown e1Rb = enemy1Turn.getReachabilityBreakdown().value(territoryName);
                    ReachabilityBreakdown e2Rb = enemy2Turn.getReachabilityBreakdown().value(territoryName);

                    if (e1Rb.total() > enemy1TurnForce) {
                        enemy1TurnForce = e1Rb.total();
                        enemy1Rb = e1Rb;
                    }
                    if (e2Rb.total() > enemy2TurnForce) {
                        enemy2TurnForce = e2Rb.total();
                        enemy2Rb = e2Rb;
                    }
                }
                float enemyStrength = qMax(static_cast<float>(enemy1TurnForce),
                                           static_cast<float>(enemy2TurnForce) * 0.5f);

                // Check if we own this territory
                bool weOwnIt = currentPlayer->ownsTerritory(territoryName);

                // Determine risk level based on force ratio
                QString riskStr, riskColor;
                float ratio = 0.0f;
                if (ourStrength < 0.01f && enemyStrength < 0.01f) {
                    riskStr = "NEUTRAL"; riskColor = "#808080";
                } else if (ourStrength < 0.01f && enemyStrength > 0.01f) {
                    riskStr = weOwnIt ? "VULNERABLE" : "ENEMY ONLY";
                    riskColor = "#B40000";
                } else if (ourStrength > 0.01f && enemyStrength < 0.01f) {
                    riskStr = "SAFE"; riskColor = "#00B400";
                } else {
                    ratio = ourStrength / enemyStrength;
                    if (ratio >= 2.0f) {
                        riskStr = "SAFE"; riskColor = "#00B400";
                    } else if (ratio >= 1.0f) {
                        riskStr = "LOW"; riskColor = "#64C864";
                    } else if (ratio >= 0.5f) {
                        riskStr = "MEDIUM"; riskColor = "#FFC800";
                    } else {
                        riskStr = "HIGH"; riskColor = "#FF3232";
                    }
                }

                lines << QString("<font color='%1'><b>Risk: %2</b></font>").arg(riskColor).arg(riskStr);
                if (ratio > 0.01f) {
                    lines << QString("  Ratio: %1").arg(ratio, 0, 'f', 2);
                }
                if (weOwnIt) {
                    lines << QString("  <font color='#006600'>Territory owned by us</font>");
                }

                lines << "";
                lines << QString("<b>Our Force Strength: %1</b>").arg(ourStrength, 0, 'f', 1);
                lines << QString("  1-turn: %1 (I:%2 C:%3 T:%4 G:%5)")
                    .arg(our1TurnForce).arg(our1Rb.infantry).arg(our1Rb.cavalry).arg(our1Rb.catapults).arg(our1Rb.galleys);
                lines << QString("  2-turn: %1 (I:%2 C:%3 T:%4 G:%5)")
                    .arg(our2TurnForce).arg(our2Rb.infantry).arg(our2Rb.cavalry).arg(our2Rb.catapults).arg(our2Rb.galleys);

                lines << "";
                lines << QString("<b>Enemy Force Strength: %1</b>").arg(enemyStrength, 0, 'f', 1);
                lines << QString("  1-turn: %1 (I:%2 C:%3 T:%4 G:%5)")
                    .arg(enemy1TurnForce).arg(enemy1Rb.infantry).arg(enemy1Rb.cavalry).arg(enemy1Rb.catapults).arg(enemy1Rb.galleys);
                lines << QString("  2-turn: %1 (I:%2 C:%3 T:%4 G:%5)")
                    .arg(enemy2TurnForce).arg(enemy2Rb.infantry).arg(enemy2Rb.cavalry).arg(enemy2Rb.catapults).arg(enemy2Rb.galleys);

                lines << "";
                lines << QString("<i>Strength = max(1-turn, 0.5×2-turn)</i>");
                break;
            }

            default:
                break;
        }

        lines << "";  // Separator before normal tooltip content
    }

    // Check if it's a sea territory
    if (m_graph->isSeaTerritory(territoryName)) {
        lines << "<i>Sea Territory</i>";
    }

    // Find owner and pieces in this territory
    QChar owner = '\0';
    QStringList buildings;
    QStringList pieces;

    for (Player *player : m_players) {
        if (!player) continue;

        // Check if player owns this territory
        if (player->getOwnedTerritories().contains(territoryName)) {
            owner = player->getId();
        }

        // Check for buildings (cities/fortifications)
        for (City *city : player->getCities()) {
            if (city->getTerritoryName() == territoryName) {
                if (city->isFortified()) {
                    buildings << QString("Fortified City (Player %1)").arg(player->getId());
                } else {
                    buildings << QString("City (Player %1)").arg(player->getId());
                }
            }
        }

        // Check for pieces
        int infantryCount = 0;
        int cavalryCount = 0;
        int catapultCount = 0;
        int galleyCount = 0;
        bool hasCaesar = false;
        QStringList generals;

        for (CaesarPiece *caesar : player->getCaesars()) {
            if (caesar->getTerritoryName() == territoryName) {
                hasCaesar = true;
            }
        }

        for (GeneralPiece *general : player->getGenerals()) {
            if (general->getTerritoryName() == territoryName) {
                generals << QString("General %1").arg(general->getNumber());
            }
        }

        for (InfantryPiece *infantry : player->getInfantry()) {
            if (infantry->getTerritoryName() == territoryName) {
                infantryCount++;
            }
        }

        for (CavalryPiece *cavalry : player->getCavalry()) {
            if (cavalry->getTerritoryName() == territoryName) {
                cavalryCount++;
            }
        }

        for (CatapultPiece *catapult : player->getCatapults()) {
            if (catapult->getTerritoryName() == territoryName) {
                catapultCount++;
            }
        }

        for (GalleyPiece *galley : player->getGalleys()) {
            if (galley->getTerritoryName() == territoryName) {
                galleyCount++;
            }
        }

        // Build pieces string for this player
        if (hasCaesar || !generals.isEmpty() || infantryCount > 0 || cavalryCount > 0 || catapultCount > 0 || galleyCount > 0) {
            QStringList playerPieces;
            playerPieces << QString("Player %1:").arg(player->getId());
            if (hasCaesar) playerPieces << "    1 Caesar";
            if (!generals.isEmpty()) playerPieces << QString("    %1 General%2").arg(generals.size()).arg(generals.size() > 1 ? "s" : "");
            if (infantryCount > 0) playerPieces << QString("    %1 Infantry").arg(infantryCount);
            if (cavalryCount > 0) playerPieces << QString("    %1 Cavalry").arg(cavalryCount);
            if (catapultCount > 0) playerPieces << QString("    %1 Catapult%2").arg(catapultCount).arg(catapultCount > 1 ? "s" : "");
            if (galleyCount > 0) playerPieces << QString("    %1 Galley%2").arg(galleyCount).arg(galleyCount > 1 ? "s" : "");

            pieces << playerPieces.join("<br>");
        }
    }

    // Add owner info
    if (owner != '\0') {
        lines << QString("<font color='blue'>Owner: Player %1</font>").arg(owner);
    } else {
        lines << "<font color='gray'>Unowned</font>";
    }

    // Add buildings
    if (!buildings.isEmpty()) {
        lines << "";
        lines << "<b>Buildings:</b>";
        for (const QString &building : buildings) {
            lines << QString("  • %1").arg(building);
        }
    }

    // Add pieces
    if (!pieces.isEmpty()) {
        lines << "";
        lines << "<b>Pieces:</b>";
        for (const QString &piece : pieces) {
            lines << QString("  • %1").arg(piece);
        }
    }

    return lines.join("<br>");
}

void GameMapWidget::playMenuClickSound(QAction *action)
{
    // Only play if this is a different action than the last one hovered AND enough time has passed
    if (m_clickSound && action && action != m_lastHoveredAction && m_clickTimer.elapsed() > 50) {
        m_lastHoveredAction = action;
        if (m_clickSound->isPlaying()) {
            m_clickSound->stop();
        }
        m_clickSound->play();
        m_clickTimer.restart();
    }
}
