#include "combatdialog.h"
#include "voxelicons.h"
#include "aiplayer.h"
#include "gamelog.h"
#include <QDebug>
#include <QMessageBox>
#include <QSet>
#include <QTimer>
#include <cstdlib>  // for rand()

CombatDialog::CombatDialog(Player *attackingPlayer,
                           Player *defendingPlayer,
                           const QString &combatTerritoryName,
                           MapWidget *mapWidget,
                           QWidget *parent)
    : QDialog(parent)
    , m_attackingPlayer(attackingPlayer)
    , m_defendingPlayer(defendingPlayer)
    , m_combatTerritoryName(combatTerritoryName)
    , m_mapWidget(mapWidget)
    , m_selectedTarget(nullptr)
    , m_isAttackersTurn(true)
    , m_retreatButton(nullptr)
    , m_attackingHeader(nullptr)
    , m_defendingHeader(nullptr)
    , m_combatResult(CombatResult::DefenderWins)  // Default to defender wins
    , m_rollingDie(nullptr)
    , m_pendingGalleyButton(nullptr)
{
    setWindowTitle(QString("Combat Resolution - %1").arg(combatTerritoryName));

    // Create rolling die widget early - needed before buttons are created
    m_rollingDie = new LAURollingDieWidget(1, this);
    m_rollingDie->hide();
    // Use fast mode when AI is playing (shows result immediately)
    if (m_attackingPlayer->isAI() || m_defendingPlayer->isAI()) {
        m_rollingDie->setFastMode(true);
    }
    connect(m_rollingDie, &LAURollingDieWidget::rollComplete, this, &CombatDialog::onRollComplete);

    // Get all pieces at combat territory
    m_attackingPieces = m_attackingPlayer->getPiecesAtTerritory(combatTerritoryName);
    m_defendingPieces = m_defendingPlayer->getPiecesAtTerritory(combatTerritoryName);

    // For LAND combat, remove beached galleys - per rules:
    // "Galleys on shore which brought land units into a province never count for land combat purposes"
    bool isLandCombat = !m_mapWidget->getGraph()->isSeaTerritory(combatTerritoryName);
    if (isLandCombat) {
        // Filter out galleys from attacking pieces
        QList<GamePiece*> filteredAttacking;
        for (GamePiece *piece : m_attackingPieces) {
            if (piece->getType() != GamePiece::Type::Galley) {
                filteredAttacking.append(piece);
            }
        }
        m_attackingPieces = filteredAttacking;

        // Filter out galleys from defending pieces
        QList<GamePiece*> filteredDefending;
        for (GamePiece *piece : m_defendingPieces) {
            if (piece->getType() != GamePiece::Type::Galley) {
                filteredDefending.append(piece);
            }
        }
        m_defendingPieces = filteredDefending;
    }

    // Check if defender has any troops (not just leaders)
    bool defenderHasTroops = false;
    for (GamePiece *piece : m_defendingPieces) {
        GamePiece::Type type = piece->getType();
        if (type == GamePiece::Type::Infantry ||
            type == GamePiece::Type::Cavalry ||
            type == GamePiece::Type::Catapult) {
            defenderHasTroops = true;
            break;
        }
    }

    // Check if attacker has any troops (not just leaders)
    bool attackerHasTroops = false;
    for (GamePiece *piece : m_attackingPieces) {
        GamePiece::Type type = piece->getType();
        if (type == GamePiece::Type::Infantry ||
            type == GamePiece::Type::Cavalry ||
            type == GamePiece::Type::Catapult) {
            attackerHasTroops = true;
            break;
        }
    }

    // Log combat start
    GAME_LOG.logCombatStart(combatTerritoryName,
                            QString("Player %1").arg(attackingPlayer->getId()),
                            QString("Player %1").arg(defendingPlayer->getId()));

    // If defender has no troops (only leaders), attacker wins automatically
    if (!defenderHasTroops && attackerHasTroops) {
        qDebug() << "Defender has no troops - attacker wins automatically";

        // Call checkCombatEnd immediately which will handle the victory
        // We'll do this after the dialog is set up, so create a minimal dialog first
        QVBoxLayout *tempLayout = new QVBoxLayout(this);

        // Add victory icon and message in horizontal layout
        QHBoxLayout *messageLayout = new QHBoxLayout();
        QLabel *iconLabel = new QLabel();
        iconLabel->setPixmap(VoxelIcons::dialogPixmap(":/images/victoryIcon.png"));
        iconLabel->setAlignment(Qt::AlignCenter);
        messageLayout->addWidget(iconLabel);

        QLabel *messageLabel = new QLabel("Defender has no troops to defend with!\n\nAttacker wins by default!");
        messageLabel->setAlignment(Qt::AlignCenter);
        messageLabel->setStyleSheet("font-size: 14pt; padding: 20px;");
        messageLayout->addWidget(messageLabel);

        tempLayout->addLayout(messageLayout);

        QPushButton *okButton = new QPushButton("Continue");
        connect(okButton, &QPushButton::clicked, [this]() {
            // Manually trigger combat end for defender with no troops
            checkCombatEnd();
        });
        tempLayout->addWidget(okButton);

        // Auto-click for AI players
        if (m_attackingPlayer->isAI() || m_defendingPlayer->isAI()) {
            QTimer::singleShot(1000, okButton, &QPushButton::click);
        }

        return;  // Skip normal combat dialog setup
    }

    // If attacker has no troops (only leaders), defender wins automatically
    if (!attackerHasTroops && defenderHasTroops) {
        qDebug() << "Attacker has no troops - defender wins automatically";

        QVBoxLayout *tempLayout = new QVBoxLayout(this);

        // Add victory icon and message in horizontal layout
        QHBoxLayout *messageLayout = new QHBoxLayout();
        QLabel *iconLabel = new QLabel();
        iconLabel->setPixmap(VoxelIcons::dialogPixmap(":/images/victoryIcon.png"));
        iconLabel->setAlignment(Qt::AlignCenter);
        messageLayout->addWidget(iconLabel);

        QLabel *messageLabel = new QLabel("Attacker has no troops!\n\nDefender wins by default!");
        messageLabel->setAlignment(Qt::AlignCenter);
        messageLabel->setStyleSheet("font-size: 14pt; padding: 20px;");
        messageLayout->addWidget(messageLabel);

        tempLayout->addLayout(messageLayout);

        QPushButton *okButton = new QPushButton("Continue");
        connect(okButton, &QPushButton::clicked, [this]() {
            // Manually trigger combat end for attacker with no troops
            checkCombatEnd();
        });
        tempLayout->addWidget(okButton);

        // Auto-click for AI players
        if (m_attackingPlayer->isAI() || m_defendingPlayer->isAI()) {
            QTimer::singleShot(1000, okButton, &QPushButton::click);
        }

        return;  // Skip normal combat dialog setup
    }

    // Main layout
    QVBoxLayout *mainLayout = new QVBoxLayout(this);
    mainLayout->setContentsMargins(10, 10, 10, 10);

    // Combat area - split into left (attacking) and right (defending)
    QHBoxLayout *combatLayout = new QHBoxLayout();

    // Left side - Attacking
    QWidget *attackingSide = createAttackingSide();
    combatLayout->addWidget(attackingSide, 0);  // 0 = don't stretch

    // Divider
    QFrame *divider = new QFrame();
    divider->setFrameShape(QFrame::VLine);
    divider->setFrameShadow(QFrame::Sunken);
    divider->setLineWidth(2);
    combatLayout->addWidget(divider, 0);  // 0 = don't stretch

    // Right side - Defending
    QWidget *defendingSide = createDefendingSide();
    combatLayout->addWidget(defendingSide, 0);  // 0 = don't stretch

    // Add stretch to push everything to the left
    combatLayout->addStretch(1);

    mainLayout->addLayout(combatLayout);

    // Bottom buttons
    QHBoxLayout *buttonLayout = new QHBoxLayout();
    buttonLayout->addStretch();

    m_retreatButton = new QPushButton("Retreat");
    connect(m_retreatButton, &QPushButton::clicked, this, &CombatDialog::onRetreatClicked);
    buttonLayout->addWidget(m_retreatButton);

    // Disable retreat button in naval combat
    if (m_mapWidget && m_mapWidget->getGraph()) {
        if (m_mapWidget->getGraph()->isSeaTerritory(m_combatTerritoryName)) {
            m_retreatButton->setEnabled(false);
            m_retreatButton->setToolTip("Retreats are not allowed in naval combat");
        }
    }

    mainLayout->addLayout(buttonLayout);

    // Update advantage display
    updateAdvantageDisplay();

    // Initialize button states - only defender's troops are clickable
    setAttackingButtonsEnabled(false);  // Disable attacker's troops (not used in combat)
    setDefendingButtonsEnabled(true);   // Enable defender's troops for attacker to target

    // Zoom map to combat territory
    m_mapWidget->zoomToTerritory(m_combatTerritoryName);
}

void CombatDialog::showCombatResult(const QString &title, const QString &message)
{
    QMessageBox msgBox(this);
    msgBox.setWindowTitle(title);
    msgBox.setText(message);
    msgBox.setIconPixmap(VoxelIcons::dialogPixmap(":/images/combatIcon.png"));

    // Auto-close after delay if both players are AI
    if (m_attackerIsAI && m_defenderIsAI) {
        QTimer::singleShot(1500, &msgBox, &QMessageBox::accept);
    }

    msgBox.exec();
}

void CombatDialog::setupAIMode(bool attackerIsAI, bool defenderIsAI, int delayMs)
{
    m_attackerIsAI = attackerIsAI;
    m_defenderIsAI = defenderIsAI;
    m_aiDelayMs = delayMs;

    // If attacker is AI, start the first move after a delay
    // (Attacker goes first, targeting defender's troops)
    if (m_attackerIsAI) {
        QTimer::singleShot(m_aiDelayMs, this, &CombatDialog::makeAIMove);
    }
}

void CombatDialog::setupAIPlayers(AIPlayer *attackerAI, AIPlayer *defenderAI)
{
    m_attackerAI = attackerAI;
    m_defenderAI = defenderAI;

    // Set flags based on whether AIPlayer instances are provided
    m_attackerIsAI = (attackerAI != nullptr);
    m_defenderIsAI = (defenderAI != nullptr);

    // Use delay from AIPlayer if available, otherwise default
    if (attackerAI) {
        m_aiDelayMs = attackerAI->getAIDelayMs();
    } else if (defenderAI) {
        m_aiDelayMs = defenderAI->getAIDelayMs();
    }

    // If attacker is AI, start the first move after a delay
    if (m_attackerIsAI) {
        QTimer::singleShot(m_aiDelayMs, this, &CombatDialog::makeAIMove);
    }
}

void CombatDialog::makeAIMove()
{
    // Determine which buttons are valid targets based on whose turn it is
    QList<QPushButton*> validTargets;

    if (m_isAttackersTurn) {
        // Attacker's turn - can target defender's troops (enabled buttons)
        for (auto it = m_defendingTroopButtons.begin(); it != m_defendingTroopButtons.end(); ++it) {
            if (it.key()->isEnabled()) {
                validTargets.append(it.key());
            }
        }
    } else {
        // Defender's turn - can target attacker's troops (enabled buttons)
        for (auto it = m_attackingTroopButtons.begin(); it != m_attackingTroopButtons.end(); ++it) {
            if (it.key()->isEnabled()) {
                validTargets.append(it.key());
            }
        }
    }

    if (validTargets.isEmpty()) {
        qDebug() << "AI: No valid targets available";
        return;
    }

    // Get the appropriate AIPlayer and target map
    AIPlayer *currentAI = m_isAttackersTurn ? m_attackerAI : m_defenderAI;
    QMap<QPushButton*, GamePiece*> &targetMap = m_isAttackersTurn ? m_defendingTroopButtons : m_attackingTroopButtons;

    // Build list of target types for AIPlayer
    QList<GamePiece::Type> targetTypes;
    for (QPushButton *btn : validTargets) {
        GamePiece *piece = targetMap.value(btn);
        targetTypes.append(piece ? piece->getType() : GamePiece::Type::Infantry);
    }

    // Select target using AIPlayer if available, otherwise fallback to simple logic
    int selectedIndex;
    if (currentAI) {
        selectedIndex = currentAI->selectCombatTarget(targetTypes);
        qDebug() << "AI: Using AIPlayer for target selection";
    } else {
        // Fallback: prioritize catapults, otherwise random
        QList<int> catapultIndices;
        for (int i = 0; i < targetTypes.size(); ++i) {
            if (targetTypes[i] == GamePiece::Type::Catapult) {
                catapultIndices.append(i);
            }
        }

        if (!catapultIndices.isEmpty()) {
            selectedIndex = catapultIndices[rand() % catapultIndices.size()];
            qDebug() << "AI: Fallback - prioritizing catapult target";
        } else {
            selectedIndex = rand() % validTargets.size();
            qDebug() << "AI: Fallback - selecting random target";
        }
    }

    // Validate index
    if (selectedIndex < 0 || selectedIndex >= validTargets.size()) {
        selectedIndex = 0;
    }

    QPushButton *targetButton = validTargets[selectedIndex];

    // Visual feedback: highlight the button as "pressed" and keep it pressed
    m_targetedButton = targetButton;
    m_targetedButtonOriginalStyle = targetButton->styleSheet();
    targetButton->setDown(true);
    targetButton->setStyleSheet(m_targetedButtonOriginalStyle + " border: 3px solid yellow;");

    // After a delay, click the button (button stays pressed until die roll completes)
    QTimer::singleShot(500, this, [this, targetButton]() {
        targetButton->click();
    });
}

QWidget* CombatDialog::createAttackingSide()
{
    QWidget *widget = new QWidget();
    QVBoxLayout *layout = new QVBoxLayout(widget);

    // Header
    m_attackingHeader = new QLabel(QString("Player %1").arg(m_attackingPlayer->getId()));
    m_attackingHeader->setStyleSheet("font-weight: bold; font-size: 12pt;");
    m_attackingHeader->setAlignment(Qt::AlignCenter);
    layout->addWidget(m_attackingHeader);

    // Win probability label
    m_attackerOddsLabel = new QLabel("Win: --%");
    m_attackerOddsLabel->setStyleSheet("font-size: 10pt; color: #006400;");
    m_attackerOddsLabel->setAlignment(Qt::AlignCenter);
    layout->addWidget(m_attackerOddsLabel);

    // Scroll area for legions
    QScrollArea *scrollArea = new QScrollArea();
    scrollArea->setWidgetResizable(true);
    scrollArea->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    scrollArea->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);

    QWidget *scrollContent = new QWidget();
    QHBoxLayout *legionsLayout = new QHBoxLayout(scrollContent);

    // First, collect all galleys and find generals/caesars on each galley
    QList<GalleyPiece*> galleys;
    QSet<int> leadersOnGalleys;  // Track which leaders are on galleys

    for (GamePiece *piece : m_attackingPieces) {
        if (piece->getType() == GamePiece::Type::Galley) {
            GalleyPiece *galley = static_cast<GalleyPiece*>(piece);
            galleys.append(galley);
        }
    }

    // Find which leaders are on galleys
    for (GamePiece *piece : m_attackingPieces) {
        if (piece->isOnGalley()) {
            leadersOnGalleys.insert(piece->getUniqueId());
        }
    }

    // Create galley widgets (with generals underneath)
    for (GalleyPiece *galley : galleys) {
        QWidget *galleyWidget = createGalleyWidget(galley, true);
        legionsLayout->addWidget(galleyWidget);
    }

    // Add leaders NOT on galleys (Caesar, General)
    for (GamePiece *piece : m_attackingPieces) {
        if (leadersOnGalleys.contains(piece->getUniqueId())) {
            continue;  // Skip leaders on galleys (already shown under galley)
        }

        if (piece->getType() == GamePiece::Type::Caesar) {
            CaesarPiece *caesar = static_cast<CaesarPiece*>(piece);
            QGroupBox *legionGroupBox = createLegionGroupBox(caesar, caesar->getLegion(), true);
            m_attackingGroupBoxes.append(legionGroupBox);
            legionsLayout->addWidget(legionGroupBox);
        } else if (piece->getType() == GamePiece::Type::General) {
            GeneralPiece *general = static_cast<GeneralPiece*>(piece);
            QGroupBox *legionGroupBox = createLegionGroupBox(general, general->getLegion(), true);
            m_attackingGroupBoxes.append(legionGroupBox);
            legionsLayout->addWidget(legionGroupBox);
        }
    }

    scrollArea->setWidget(scrollContent);
    layout->addWidget(scrollArea);

    return widget;
}

QWidget* CombatDialog::createDefendingSide()
{
    QWidget *widget = new QWidget();
    QVBoxLayout *layout = new QVBoxLayout(widget);

    // Header
    m_defendingHeader = new QLabel(QString("Player %1").arg(m_defendingPlayer->getId()));
    m_defendingHeader->setStyleSheet("font-weight: bold; font-size: 12pt;");
    m_defendingHeader->setAlignment(Qt::AlignCenter);
    layout->addWidget(m_defendingHeader);

    // Win probability label
    m_defenderOddsLabel = new QLabel("Win: --%");
    m_defenderOddsLabel->setStyleSheet("font-size: 10pt; color: #8B0000;");
    m_defenderOddsLabel->setAlignment(Qt::AlignCenter);
    layout->addWidget(m_defenderOddsLabel);

    // Scroll area for legions
    QScrollArea *scrollArea = new QScrollArea();
    scrollArea->setWidgetResizable(true);
    scrollArea->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    scrollArea->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);

    QWidget *scrollContent = new QWidget();
    QHBoxLayout *legionsLayout = new QHBoxLayout(scrollContent);

    // First, collect all galleys and find generals/caesars on each galley
    QList<GalleyPiece*> galleys;
    QSet<int> leadersOnGalleys;  // Track which leaders are on galleys

    for (GamePiece *piece : m_defendingPieces) {
        if (piece->getType() == GamePiece::Type::Galley) {
            GalleyPiece *galley = static_cast<GalleyPiece*>(piece);
            galleys.append(galley);
        }
    }

    // Find which leaders are on galleys
    for (GamePiece *piece : m_defendingPieces) {
        if (piece->isOnGalley()) {
            leadersOnGalleys.insert(piece->getUniqueId());
        }
    }

    // Create galley widgets (with generals underneath)
    for (GalleyPiece *galley : galleys) {
        QWidget *galleyWidget = createGalleyWidget(galley, false);
        legionsLayout->addWidget(galleyWidget);
    }

    // Find all leaders NOT on galleys (Caesar, General) and unled troops
    QList<GamePiece*> unledTroops;

    for (GamePiece *piece : m_defendingPieces) {
        if (leadersOnGalleys.contains(piece->getUniqueId())) {
            continue;  // Skip leaders on galleys (already shown under galley)
        }

        if (piece->getType() == GamePiece::Type::Caesar) {
            CaesarPiece *caesar = static_cast<CaesarPiece*>(piece);
            QGroupBox *legionGroupBox = createLegionGroupBox(caesar, caesar->getLegion(), false);
            m_defendingGroupBoxes.append(legionGroupBox);
            legionsLayout->addWidget(legionGroupBox);
        } else if (piece->getType() == GamePiece::Type::General) {
            GeneralPiece *general = static_cast<GeneralPiece*>(piece);
            QGroupBox *legionGroupBox = createLegionGroupBox(general, general->getLegion(), false);
            m_defendingGroupBoxes.append(legionGroupBox);
            legionsLayout->addWidget(legionGroupBox);
        } else if (piece->getType() == GamePiece::Type::Infantry ||
                   piece->getType() == GamePiece::Type::Cavalry ||
                   piece->getType() == GamePiece::Type::Catapult) {
            // Check if this troop is part of any legion
            bool inLegion = false;
            for (GamePiece *leader : m_defendingPieces) {
                QList<int> legion;
                if (leader->getType() == GamePiece::Type::Caesar) {
                    legion = static_cast<CaesarPiece*>(leader)->getLegion();
                } else if (leader->getType() == GamePiece::Type::General) {
                    legion = static_cast<GeneralPiece*>(leader)->getLegion();
                } else if (leader->getType() == GamePiece::Type::Galley) {
                    legion = static_cast<GalleyPiece*>(leader)->getLegion();
                }

                if (legion.contains(piece->getUniqueId())) {
                    inLegion = true;
                    break;
                }
            }

            if (!inLegion) {
                unledTroops.append(piece);
            }
        }
    }

    // Add unled troops columns (max 6 troops per column)
    if (!unledTroops.isEmpty()) {
        int troopsPerColumn = 6;
        int totalUnledTroops = unledTroops.size();

        for (int i = 0; i < totalUnledTroops; i += troopsPerColumn) {
            // Get the next batch of troops (up to 6)
            QList<GamePiece*> troopBatch;
            for (int j = i; j < i + troopsPerColumn && j < totalUnledTroops; ++j) {
                troopBatch.append(unledTroops[j]);
            }

            // Create a group box for this batch
            QGroupBox *unledGroupBox = createUnledTroopsGroupBox(troopBatch, false);
            m_defendingGroupBoxes.append(unledGroupBox);
            legionsLayout->addWidget(unledGroupBox);
        }
    }

    scrollArea->setWidget(scrollContent);
    layout->addWidget(scrollArea);

    return widget;
}

QGroupBox* CombatDialog::createLegionGroupBox(GamePiece *leader, const QList<int> &legionIds, bool isAttacker)
{
    // Create group box title
    QString leaderName;
    if (leader->getType() == GamePiece::Type::Caesar) {
        leaderName = QString("Caesar %1").arg(leader->getPlayer());
    } else if (leader->getType() == GamePiece::Type::General) {
        GeneralPiece *general = static_cast<GeneralPiece*>(leader);
        leaderName = QString("General %1 #%2").arg(leader->getPlayer()).arg(general->getNumber());
    } else if (leader->getType() == GamePiece::Type::Galley) {
        leaderName = QString("Galley %1").arg(leader->getPlayer());
    }

    // Create group box with leader name as title
    QGroupBox *groupBox = new QGroupBox(leaderName);
    groupBox->setFixedWidth(150);
    QVBoxLayout *layout = new QVBoxLayout(groupBox);
    layout->setSpacing(5);

    // Add territory info - retreat option for attackers, defending location for defenders
    if (isAttacker) {
        // Attackers can retreat to their last territory
        QString lastTerritoryName;
        if (leader->getType() == GamePiece::Type::Caesar) {
            CaesarPiece *caesar = static_cast<CaesarPiece*>(leader);
            if (caesar->hasLastTerritory()) {
                lastTerritoryName = caesar->getLastTerritoryName();
            }
        } else if (leader->getType() == GamePiece::Type::General) {
            GeneralPiece *general = static_cast<GeneralPiece*>(leader);
            if (general->hasLastTerritory()) {
                lastTerritoryName = general->getLastTerritoryName();
            }
        } else if (leader->getType() == GamePiece::Type::Galley) {
            GalleyPiece *galley = static_cast<GalleyPiece*>(leader);
            if (galley->hasLastTerritory()) {
                lastTerritoryName = galley->getLastTerritoryName();
            }
        }

        if (!lastTerritoryName.isEmpty()) {
            QLabel *retreatLabel = new QLabel(QString("Retreat to: %1").arg(lastTerritoryName));
            retreatLabel->setStyleSheet("font-size: 9pt; color: #666; font-style: italic; padding: 2px;");
            retreatLabel->setAlignment(Qt::AlignCenter);
            layout->addWidget(retreatLabel);
        }
    } else {
        // Defenders cannot retreat - show the territory they are defending
        QLabel *territoryLabel = new QLabel(QString("Defending: %1").arg(m_combatTerritoryName));
        territoryLabel->setStyleSheet("font-size: 9pt; color: #666; font-style: italic; padding: 2px;");
        territoryLabel->setAlignment(Qt::AlignCenter);
        layout->addWidget(territoryLabel);
    }

    // Add troops in legion
    Player *owningPlayer = (leader->getPlayer() == m_attackingPlayer->getId()) ? m_attackingPlayer : m_defendingPlayer;
    QList<GamePiece*> allPieces = owningPlayer->getPiecesAtTerritory(m_combatTerritoryName);

    for (int pieceId : legionIds) {
        for (GamePiece *piece : allPieces) {
            if (piece->getUniqueId() == pieceId) {
                QString troopType;
                QString iconPath;
                if (piece->getType() == GamePiece::Type::Infantry) {
                    troopType = "Infantry";
                    iconPath = ":/images/infantryIcon.png";
                } else if (piece->getType() == GamePiece::Type::Cavalry) {
                    troopType = "Cavalry";
                    iconPath = ":/images/cavalryIcon.png";
                } else if (piece->getType() == GamePiece::Type::Catapult) {
                    troopType = "Catapult";
                    iconPath = ":/images/catapultIcon.png";
                }

                QPushButton *troopButton = new QPushButton(QString("%1\nID: %2").arg(troopType).arg(piece->getSerialNumber()));
                troopButton->setIcon(VoxelIcons::icon(iconPath));
                troopButton->setIconSize(QSize(24, 24));
                troopButton->setMinimumHeight(40);
                troopButton->setMaximumWidth(140);  // Fixed width for buttons

                QColor color = getTroopColor(piece->getType());
                troopButton->setStyleSheet(QString("background-color: %1;").arg(color.name()));

                // Store button-to-piece mapping
                if (isAttacker) {
                    m_attackingTroopButtons[troopButton] = piece;
                } else {
                    m_defendingTroopButtons[troopButton] = piece;
                }
                // Connect button click to rolling die widget
                connect(troopButton, &QPushButton::clicked, m_rollingDie, &LAURollingDieWidget::startRoll);

                layout->addWidget(troopButton);
                break;
            }
        }
    }

    layout->addStretch();

    return groupBox;
}

QGroupBox* CombatDialog::createUnledTroopsGroupBox(const QList<GamePiece*> &troops, bool isAttacker)
{
    // Create group box with "Unled Troops" as title
    QGroupBox *groupBox = new QGroupBox("Unled Troops");
    groupBox->setFixedWidth(150);
    QVBoxLayout *layout = new QVBoxLayout(groupBox);
    layout->setSpacing(5);

    // Add territory info (current combat location)
    if (m_mapWidget) {
        QLabel *territoryLabel = new QLabel(m_combatTerritoryName);
        territoryLabel->setStyleSheet("font-size: 9pt; color: #666; font-style: italic; padding: 2px;");
        territoryLabel->setAlignment(Qt::AlignCenter);
        layout->addWidget(territoryLabel);
    }

    // Add each troop
    for (GamePiece *piece : troops) {
        QString troopType;
        QString iconPath;
        if (piece->getType() == GamePiece::Type::Infantry) {
            troopType = "Infantry";
            iconPath = ":/images/infantryIcon.png";
        } else if (piece->getType() == GamePiece::Type::Cavalry) {
            troopType = "Cavalry";
            iconPath = ":/images/cavalryIcon.png";
        } else if (piece->getType() == GamePiece::Type::Catapult) {
            troopType = "Catapult";
            iconPath = ":/images/catapultIcon.png";
        }

        QPushButton *troopButton = new QPushButton(QString("%1\nID: %2").arg(troopType).arg(piece->getSerialNumber()));
        troopButton->setIcon(VoxelIcons::icon(iconPath));
        troopButton->setIconSize(QSize(24, 24));
        troopButton->setMinimumHeight(40);
        troopButton->setMaximumWidth(140);  // Fixed width for buttons

        QColor color = getTroopColor(piece->getType());
        troopButton->setStyleSheet(QString("background-color: %1;").arg(color.name()));

        // Store button-to-piece mapping
        if (isAttacker) {
            m_attackingTroopButtons[troopButton] = piece;
        } else {
            m_defendingTroopButtons[troopButton] = piece;
        }
        // Connect button click to rolling die widget
        connect(troopButton, &QPushButton::clicked, m_rollingDie, &LAURollingDieWidget::startRoll);

        layout->addWidget(troopButton);
    }

    layout->addStretch();

    return groupBox;
}

QWidget* CombatDialog::createGalleyWidget(GalleyPiece *galley, bool isAttacker)
{
    QWidget *widget = new QWidget();
    QVBoxLayout *mainLayout = new QVBoxLayout(widget);
    mainLayout->setSpacing(5);
    mainLayout->setContentsMargins(2, 2, 2, 2);

    // Create galley button at top
    QPushButton *galleyButton = new QPushButton(QString("Galley\nID: %1").arg(galley->getSerialNumber()));
    galleyButton->setIcon(VoxelIcons::icon(":/images/galleyIcon.png"));
    galleyButton->setIconSize(QSize(32, 32));
    galleyButton->setMinimumHeight(50);
    galleyButton->setStyleSheet("background-color: #4682B4; color: white; font-weight: bold;");  // Steel blue

    // Track the galley button - galleys need validation before rolling (check for passengers)
    if (isAttacker) {
        m_attackingGalleyButtons[galleyButton] = galley;
        connect(galleyButton, &QPushButton::clicked, this, &CombatDialog::onAttackingGalleyClicked);
    } else {
        m_defendingGalleyButtons[galleyButton] = galley;
        connect(galleyButton, &QPushButton::clicked, this, &CombatDialog::onDefendingGalleyClicked);
    }

    mainLayout->addWidget(galleyButton);

    // Find all leaders (Caesar/General) on this galley
    QList<GamePiece*> &pieces = isAttacker ? m_attackingPieces : m_defendingPieces;
    QList<GamePiece*> leadersOnThisGalley;

    for (GamePiece *piece : pieces) {
        if (piece->isOnGalley() && piece->getOnGalley() == galley->getSerialNumber()) {
            if (piece->getType() == GamePiece::Type::Caesar ||
                piece->getType() == GamePiece::Type::General) {
                leadersOnThisGalley.append(piece);
            }
        }
    }

    // Create horizontal layout for generals underneath the galley
    QHBoxLayout *generalsLayout = new QHBoxLayout();
    generalsLayout->setSpacing(2);

    if (leadersOnThisGalley.isEmpty()) {
        // No passengers - create empty placeholder
        QGroupBox *emptyBox = createEmptyGeneralGroupBox();
        generalsLayout->addWidget(emptyBox);
    } else {
        // Add each leader with their legion
        for (GamePiece *leader : leadersOnThisGalley) {
            QList<int> legionIds;
            if (leader->getType() == GamePiece::Type::Caesar) {
                legionIds = static_cast<CaesarPiece*>(leader)->getLegion();
            } else if (leader->getType() == GamePiece::Type::General) {
                legionIds = static_cast<GeneralPiece*>(leader)->getLegion();
            }

            QGroupBox *legionGroupBox = createLegionGroupBox(leader, legionIds, isAttacker);
            if (isAttacker) {
                m_attackingGroupBoxes.append(legionGroupBox);
            } else {
                m_defendingGroupBoxes.append(legionGroupBox);
            }
            generalsLayout->addWidget(legionGroupBox);
        }
    }

    mainLayout->addLayout(generalsLayout);

    // Update galley button enabled state based on whether it has TROOPS
    // Generals can "swim" - they don't protect the galley from being targeted
    // Galley is targetable when it has no troops, even if general is still aboard
    bool hasTroops = false;

    // Check if there are any troops on this galley
    for (GamePiece *piece : pieces) {
        if (piece->isOnGalley() && piece->getOnGalley() == galley->getSerialNumber()) {
            if (piece->getType() == GamePiece::Type::Infantry ||
                piece->getType() == GamePiece::Type::Cavalry ||
                piece->getType() == GamePiece::Type::Catapult) {
                hasTroops = true;
                break;
            }
        }
    }

    // Store whether galley is targetable (will be used during combat)
    // "hasPassengers" here really means "has troops" - generals don't count
    galleyButton->setProperty("hasPassengers", hasTroops);

    return widget;
}

QGroupBox* CombatDialog::createEmptyGeneralGroupBox()
{
    QGroupBox *groupBox = new QGroupBox("(Empty)");
    groupBox->setFixedWidth(150);
    QVBoxLayout *layout = new QVBoxLayout(groupBox);

    QLabel *emptyLabel = new QLabel("No passengers");
    emptyLabel->setStyleSheet("font-size: 9pt; color: #888; font-style: italic;");
    emptyLabel->setAlignment(Qt::AlignCenter);
    layout->addWidget(emptyLabel);

    layout->addStretch();

    return groupBox;
}

void CombatDialog::setAttackingButtonsEnabled(bool enabled)
{
    for (QGroupBox *groupBox : m_attackingGroupBoxes) {
        groupBox->setEnabled(enabled);
    }

    // Enable/disable galley buttons - only enable if they have no passengers
    for (auto it = m_attackingGalleyButtons.begin(); it != m_attackingGalleyButtons.end(); ++it) {
        QPushButton *button = it.key();
        bool hasPassengers = button->property("hasPassengers").toBool();
        // Galley button is only enabled if the side is enabled AND it has no passengers
        button->setEnabled(enabled && !hasPassengers);
    }
}

void CombatDialog::setDefendingButtonsEnabled(bool enabled)
{
    for (QGroupBox *groupBox : m_defendingGroupBoxes) {
        groupBox->setEnabled(enabled);
    }

    // Enable/disable galley buttons - only enable if they have no passengers
    for (auto it = m_defendingGalleyButtons.begin(); it != m_defendingGalleyButtons.end(); ++it) {
        QPushButton *button = it.key();
        bool hasPassengers = button->property("hasPassengers").toBool();
        // Galley button is only enabled if the side is enabled AND it has no passengers
        button->setEnabled(enabled && !hasPassengers);
    }
}

void CombatDialog::updateGalleyPassengerStatus(const QString &galleySerialNumber, bool isAttacker)
{
    if (galleySerialNumber.isEmpty()) return;

    // Find the galley button with this serial number
    QMap<QPushButton*, GalleyPiece*> &galleyButtons = isAttacker ? m_attackingGalleyButtons : m_defendingGalleyButtons;

    for (auto it = galleyButtons.begin(); it != galleyButtons.end(); ++it) {
        GalleyPiece *galley = it.value();
        if (galley && galley->getSerialNumber() == galleySerialNumber) {
            QPushButton *button = it.key();

            // Check if there are any remaining TROOPS on this galley
            // Generals can "swim" - they don't protect the galley
            // Galley is targetable when it has no troops, even if general is still aboard
            bool hasTroops = false;
            QMap<QPushButton*, GamePiece*> &troopButtons = isAttacker ? m_attackingTroopButtons : m_defendingTroopButtons;
            for (auto troopIt = troopButtons.begin(); troopIt != troopButtons.end(); ++troopIt) {
                GamePiece *piece = troopIt.value();
                if (piece && piece->isOnGalley() && piece->getOnGalley() == galleySerialNumber) {
                    hasTroops = true;
                    break;
                }
            }

            // Update the button property - galley is targetable when no troops aboard
            // (generals can swim, they're dealt with at end of combat)
            button->setProperty("hasPassengers", hasTroops);

            qDebug() << "Updated galley" << galleySerialNumber << "hasTroops:" << hasTroops;
            break;
        }
    }
}
void CombatDialog::onAttackingGalleyClicked()
{
    QPushButton *clickedButton = qobject_cast<QPushButton*>(sender());
    if (!clickedButton) return;

    GalleyPiece *galley = m_attackingGalleyButtons[clickedButton];
    if (!galley) return;

    // Check if galley still has troops - if so, can't target it
    bool hasTroops = clickedButton->property("hasPassengers").toBool();
    if (hasTroops) {
        QMessageBox::warning(this, "Cannot Target Galley",
            "This galley still has troops aboard!\n\n"
            "You must destroy all troops on the galley before you can sink it.\n"
            "(Generals can swim - they don't protect the galley)");
        return;
    }

    qDebug() << "Defender attacking attacking galley ID" << galley->getSerialNumber();

    // Disable all buttons during combat resolution
    setDefendingButtonsEnabled(false);
    setAttackingButtonsEnabled(false);

    // Store button for onRollComplete and start the die roll
    m_pendingGalleyButton = clickedButton;
    m_rollingDie->startRoll();
}

void CombatDialog::onDefendingGalleyClicked()
{
    QPushButton *clickedButton = qobject_cast<QPushButton*>(sender());
    if (!clickedButton) return;

    GalleyPiece *galley = m_defendingGalleyButtons[clickedButton];
    if (!galley) return;

    // Check if galley still has troops - if so, can't target it
    bool hasTroops = clickedButton->property("hasPassengers").toBool();
    if (hasTroops) {
        QMessageBox::warning(this, "Cannot Target Galley",
            "This galley still has troops aboard!\n\n"
            "You must destroy all troops on the galley before you can sink it.\n"
            "(Generals can swim - they don't protect the galley)");
        return;
    }

    qDebug() << "Attacker attacking defending galley ID" << galley->getSerialNumber();

    // Disable all buttons during combat resolution
    setDefendingButtonsEnabled(false);
    setAttackingButtonsEnabled(false);

    // Store button for onRollComplete and start the die roll
    m_pendingGalleyButton = clickedButton;
    m_rollingDie->startRoll();
}

void CombatDialog::onRollComplete(int dieValue, QObject *senderObj)
{
    QPushButton *clickedButton = qobject_cast<QPushButton*>(senderObj);

    // If no sender from die widget, check if we have a pending galley button
    if (!clickedButton && m_pendingGalleyButton) {
        clickedButton = m_pendingGalleyButton;
        m_pendingGalleyButton = nullptr;
    }

    if (!clickedButton) {
        qDebug() << "onRollComplete: No button found!";
        return;
    }

    qDebug() << "Roll complete! Die value:" << dieValue;

    // Disable buttons during processing
    setDefendingButtonsEnabled(false);
    setAttackingButtonsEnabled(false);

    // Determine what type of target was clicked
    bool isDefendingTroop = m_defendingTroopButtons.contains(clickedButton);
    bool isAttackingTroop = m_attackingTroopButtons.contains(clickedButton);
    bool isDefendingGalley = m_defendingGalleyButtons.contains(clickedButton);
    bool isAttackingGalley = m_attackingGalleyButtons.contains(clickedButton);

    if (isDefendingTroop) {
        // Attacker attacked a defending troop
        GamePiece *defendingPiece = m_defendingTroopButtons[clickedButton];
        if (!defendingPiece) return;

        // Calculate attacker's advantage and resolve
        int advantage = getNetAdvantage(true);
        bool isHit = resolveAttack(defendingPiece->getType(), advantage, dieValue);

        QString resultMessage;
        if (isHit) {
            resultMessage = QString("HIT! Roll: %1 + Advantage: %2 = %3\n\nDefending troop (ID: %4) has been destroyed.")
                                .arg(dieValue).arg(advantage).arg(dieValue + advantage).arg(defendingPiece->getSerialNumber());
        } else {
            resultMessage = QString("MISS! Roll: %1 + Advantage: %2 = %3\n\nDefending troop (ID: %4) survived.")
                                .arg(dieValue).arg(advantage).arg(dieValue + advantage).arg(defendingPiece->getSerialNumber());
        }
        // Blow the piece apart now, so it explodes while the result is on screen
        if (isHit) m_mapWidget->explodePiece(defendingPiece);
        showCombatResult("Combat Result", resultMessage);

        // Release the targeted button visual feedback
        if (m_targetedButton) {
            m_targetedButton->setDown(false);
            m_targetedButton->setStyleSheet(m_targetedButtonOriginalStyle);
            m_targetedButton = nullptr;
        }

        if (isHit) {
            QString pieceTypeName = defendingPiece->getType() == GamePiece::Type::Infantry ? "Infantry" :
                                    defendingPiece->getType() == GamePiece::Type::Cavalry ? "Cavalry" : "Catapult";
            GAME_LOG.logCombatCasualty(QString("Player %1").arg(m_defendingPlayer->getId()),
                                       pieceTypeName, m_combatTerritoryName);
            QString galleySerial = defendingPiece->isOnGalley() ? defendingPiece->getOnGalley() : QString();
            removeTroopButton(clickedButton);
            if (defendingPiece->getType() == GamePiece::Type::Infantry) {
                m_defendingPlayer->removeInfantry(static_cast<InfantryPiece*>(defendingPiece));
            } else if (defendingPiece->getType() == GamePiece::Type::Cavalry) {
                m_defendingPlayer->removeCavalry(static_cast<CavalryPiece*>(defendingPiece));
            } else if (defendingPiece->getType() == GamePiece::Type::Catapult) {
                m_defendingPlayer->removeCatapult(static_cast<CatapultPiece*>(defendingPiece));
            }
            defendingPiece->deleteLater();
            m_mapWidget->update();  // Update map to show troop removed
            if (!galleySerial.isEmpty()) {
                updateGalleyPassengerStatus(galleySerial, false);
            }
            updateAdvantageDisplay();
            if (checkCombatEnd()) return;
        }
        // Switch to defender's turn
        m_isAttackersTurn = false;
        setAttackingButtonsEnabled(true);
        setDefendingButtonsEnabled(false);
        if (m_defenderIsAI) {
            QTimer::singleShot(m_aiDelayMs, this, &CombatDialog::makeAIMove);
        }

    } else if (isAttackingTroop) {
        // Defender attacked an attacking troop
        GamePiece *attackingPiece = m_attackingTroopButtons[clickedButton];
        if (!attackingPiece) return;

        // Calculate defender's advantage and resolve
        int advantage = getNetAdvantage(false);
        bool isHit = resolveAttack(attackingPiece->getType(), advantage, dieValue);

        QString resultMessage;
        if (isHit) {
            resultMessage = QString("HIT! Roll: %1 + Advantage: %2 = %3\n\nAttacking troop (ID: %4) has been destroyed.")
                                .arg(dieValue).arg(advantage).arg(dieValue + advantage).arg(attackingPiece->getSerialNumber());
        } else {
            resultMessage = QString("MISS! Roll: %1 + Advantage: %2 = %3\n\nAttacking troop (ID: %4) survived.")
                                .arg(dieValue).arg(advantage).arg(dieValue + advantage).arg(attackingPiece->getSerialNumber());
        }
        // Blow the piece apart now, so it explodes while the result is on screen
        if (isHit) m_mapWidget->explodePiece(attackingPiece);
        showCombatResult("Combat Result", resultMessage);

        // Release the targeted button visual feedback
        if (m_targetedButton) {
            m_targetedButton->setDown(false);
            m_targetedButton->setStyleSheet(m_targetedButtonOriginalStyle);
            m_targetedButton = nullptr;
        }

        if (isHit) {
            QString pieceTypeName = attackingPiece->getType() == GamePiece::Type::Infantry ? "Infantry" :
                                    attackingPiece->getType() == GamePiece::Type::Cavalry ? "Cavalry" : "Catapult";
            GAME_LOG.logCombatCasualty(QString("Player %1").arg(m_attackingPlayer->getId()),
                                       pieceTypeName, m_combatTerritoryName);
            QString galleySerial = attackingPiece->isOnGalley() ? attackingPiece->getOnGalley() : QString();
            removeTroopButton(clickedButton);
            if (attackingPiece->getType() == GamePiece::Type::Infantry) {
                m_attackingPlayer->removeInfantry(static_cast<InfantryPiece*>(attackingPiece));
            } else if (attackingPiece->getType() == GamePiece::Type::Cavalry) {
                m_attackingPlayer->removeCavalry(static_cast<CavalryPiece*>(attackingPiece));
            } else if (attackingPiece->getType() == GamePiece::Type::Catapult) {
                m_attackingPlayer->removeCatapult(static_cast<CatapultPiece*>(attackingPiece));
            }
            attackingPiece->deleteLater();
            m_mapWidget->update();  // Update map to show troop removed
            if (!galleySerial.isEmpty()) {
                updateGalleyPassengerStatus(galleySerial, true);
            }
            updateAdvantageDisplay();
            if (checkCombatEnd()) return;
        }
        // Switch back to attacker's turn
        m_isAttackersTurn = true;
        setDefendingButtonsEnabled(true);
        setAttackingButtonsEnabled(false);
        if (m_attackerIsAI) {
            // Check if AI should retreat (win chance below 20% and retreat is allowed)
            CombatProbability prob = m_combatSimulator.calculateWinProbability(1000);
            bool canRetreat = m_retreatButton && m_retreatButton->isEnabled();
            if (canRetreat && prob.attackerWinChance < 0.20) {
                qDebug() << "AI attacker retreating - win chance:" << (prob.attackerWinChance * 100) << "%";
                QTimer::singleShot(m_aiDelayMs, this, &CombatDialog::onRetreatClicked);
            } else {
                QTimer::singleShot(m_aiDelayMs, this, &CombatDialog::makeAIMove);
            }
        }

    } else if (isDefendingGalley) {
        // Attacker attacked a defending galley
        GalleyPiece *galley = m_defendingGalleyButtons[clickedButton];
        if (!galley) return;

        // Galley combat: need 3+ to hit (no advantage modifier)
        bool isHit = (dieValue >= 3);

        QString resultMessage;
        if (isHit) {
            resultMessage = QString("SUNK! Roll: %1 (needed 3+)\n\nDefending galley (ID: %2) has been destroyed.")
                                .arg(dieValue).arg(galley->getSerialNumber());
        } else {
            resultMessage = QString("MISS! Roll: %1 (needed 3+)\n\nDefending galley (ID: %2) survived.")
                                .arg(dieValue).arg(galley->getSerialNumber());
        }
        // Blow the piece apart now, so it explodes while the result is on screen
        if (isHit) m_mapWidget->explodePiece(galley);
        showCombatResult("Naval Combat Result", resultMessage);

        // Release the targeted button visual feedback
        if (m_targetedButton) {
            m_targetedButton->setDown(false);
            m_targetedButton->setStyleSheet(m_targetedButtonOriginalStyle);
            m_targetedButton = nullptr;
        }

        if (isHit) {
            clickedButton->hide();
            clickedButton->deleteLater();
            m_defendingGalleyButtons.remove(clickedButton);
            m_defendingPlayer->removeGalley(galley);
            galley->deleteLater();
            if (checkCombatEnd()) return;
        }
        // Switch to defender's turn
        m_isAttackersTurn = false;
        setAttackingButtonsEnabled(true);
        setDefendingButtonsEnabled(false);
        if (m_defenderIsAI) {
            QTimer::singleShot(m_aiDelayMs, this, &CombatDialog::makeAIMove);
        }

    } else if (isAttackingGalley) {
        // Defender attacked an attacking galley
        GalleyPiece *galley = m_attackingGalleyButtons[clickedButton];
        if (!galley) return;

        // Galley combat: need 3+ to hit (no advantage modifier)
        bool isHit = (dieValue >= 3);

        QString resultMessage;
        if (isHit) {
            resultMessage = QString("SUNK! Roll: %1 (needed 3+)\n\nAttacking galley (ID: %2) has been destroyed.")
                                .arg(dieValue).arg(galley->getSerialNumber());
        } else {
            resultMessage = QString("MISS! Roll: %1 (needed 3+)\n\nAttacking galley (ID: %2) survived.")
                                .arg(dieValue).arg(galley->getSerialNumber());
        }
        // Blow the piece apart now, so it explodes while the result is on screen
        if (isHit) m_mapWidget->explodePiece(galley);
        showCombatResult("Naval Combat Result", resultMessage);

        // Release the targeted button visual feedback
        if (m_targetedButton) {
            m_targetedButton->setDown(false);
            m_targetedButton->setStyleSheet(m_targetedButtonOriginalStyle);
            m_targetedButton = nullptr;
        }

        if (isHit) {
            clickedButton->hide();
            clickedButton->deleteLater();
            m_attackingGalleyButtons.remove(clickedButton);
            m_attackingPlayer->removeGalley(galley);
            galley->deleteLater();
            if (checkCombatEnd()) return;
        }
        // Switch back to attacker's turn
        m_isAttackersTurn = true;
        setDefendingButtonsEnabled(true);
        setAttackingButtonsEnabled(false);
        if (m_attackerIsAI) {
            // Check if AI should retreat (win chance below 20% and retreat is allowed)
            CombatProbability prob = m_combatSimulator.calculateWinProbability(1000);
            bool canRetreat = m_retreatButton && m_retreatButton->isEnabled();
            if (canRetreat && prob.attackerWinChance < 0.20) {
                qDebug() << "AI attacker retreating - win chance:" << (prob.attackerWinChance * 100) << "%";
                QTimer::singleShot(m_aiDelayMs, this, &CombatDialog::onRetreatClicked);
            } else {
                QTimer::singleShot(m_aiDelayMs, this, &CombatDialog::makeAIMove);
            }
        }
    }
}

void CombatDialog::onRetreatClicked()
{
    // Move all attacking leaders (and their troops) back to their last territory
    // Use fresh lists from player to avoid dangling pointers

    qDebug() << "=== RETREAT CLICKED ===";
    qDebug() << "Combat territory:" << m_combatTerritoryName;

    // Get all attacking pieces at combat territory for troop lookup
    QList<GamePiece*> allAttackingPieces = m_attackingPlayer->getPiecesAtTerritory(m_combatTerritoryName);
    qDebug() << "Found" << allAttackingPieces.size() << "attacking pieces at combat territory";

    // Process generals
    for (GeneralPiece *general : m_attackingPlayer->getGenerals()) {
        qDebug() << "Checking general #" << general->getNumber() << "at territory:" << general->getTerritoryName() << "hasLastTerritory:" << general->hasLastTerritory();
        if (general && general->getTerritoryName() == m_combatTerritoryName && general->hasLastTerritory()) {
            QString retreatTerritoryName = general->getLastTerritoryName();

            qDebug() << "Retreating general to" << retreatTerritoryName;
            general->setTerritoryName(retreatTerritoryName);

            // Move all troops in this general's legion
            QList<int> legion = general->getLegion();
            qDebug() << "  General's legion has" << legion.size() << "troops:" << legion;
            for (GamePiece *piece : allAttackingPieces) {
                if (piece && legion.contains(piece->getUniqueId())) {
                    qDebug() << "    Retreating troop ID:" << piece->getUniqueId();
                    piece->setTerritoryName(retreatTerritoryName);
                }
            }
        }
    }

    // Process caesars
    for (CaesarPiece *caesar : m_attackingPlayer->getCaesars()) {
        if (caesar && caesar->getTerritoryName() == m_combatTerritoryName && caesar->hasLastTerritory()) {
            QString retreatTerritoryName = caesar->getLastTerritoryName();

            qDebug() << "Retreating caesar to" << retreatTerritoryName;
            caesar->setTerritoryName(retreatTerritoryName);

            // Move all troops in this caesar's legion
            QList<int> legion = caesar->getLegion();
            qDebug() << "  Caesar's legion has" << legion.size() << "troops:" << legion;
            for (GamePiece *piece : allAttackingPieces) {
                if (piece && legion.contains(piece->getUniqueId())) {
                    qDebug() << "    Retreating troop ID:" << piece->getUniqueId();
                    piece->setTerritoryName(retreatTerritoryName);
                }
            }
        }
    }

    // Process galleys
    for (GalleyPiece *galley : m_attackingPlayer->getGalleys()) {
        if (galley && galley->getTerritoryName() == m_combatTerritoryName && galley->hasLastTerritory()) {
            QString retreatTerritoryName = galley->getLastTerritoryName();

            qDebug() << "Retreating galley to" << retreatTerritoryName;
            galley->setTerritoryName(retreatTerritoryName);

            // Move all troops in this galley's legion
            QList<int> legion = galley->getLegion();
            qDebug() << "  Galley's legion has" << legion.size() << "troops:" << legion;
            for (GamePiece *piece : allAttackingPieces) {
                if (piece && legion.contains(piece->getUniqueId())) {
                    qDebug() << "    Retreating troop ID:" << piece->getUniqueId();
                    piece->setTerritoryName(retreatTerritoryName);
                }
            }
        }
    }

    // Unclaim the combat territory from the attacker (they retreated and left)
    if (m_attackingPlayer->ownsTerritory(m_combatTerritoryName)) {
        qDebug() << "Unclaiming territory" << m_combatTerritoryName << "from retreating attacker" << m_attackingPlayer->getId();
        m_attackingPlayer->unclaimTerritory(m_combatTerritoryName);
    }

    // Log the retreat
    GAME_LOG.logCombatRetreat(QString("Player %1").arg(m_attackingPlayer->getId()),
                              m_combatTerritoryName, "previous territory");

    QMessageBox retreatMsg(this);
    retreatMsg.setWindowTitle("Retreat");
    retreatMsg.setText("Attacker has retreated! Surviving troops have returned to their previous territory.");
    retreatMsg.setIconPixmap(VoxelIcons::dialogPixmap(":/images/retreatIcon.png"));
    retreatMsg.setStandardButtons(QMessageBox::Ok);
    if (m_attackerIsAI && m_defenderIsAI) {
        QTimer::singleShot(1500, &retreatMsg, &QMessageBox::accept);
    }
    retreatMsg.exec();

    m_combatResult = CombatResult::AttackerRetreats;
    accept();
}

int CombatDialog::calculateAttackerAdvantage() const
{
    int advantage = 0;

    // Count catapults in attacking troops
    for (GamePiece *piece : m_attackingTroopButtons.values()) {
        if (piece && piece->getType() == GamePiece::Type::Catapult) {
            advantage++;
        }
    }

    return advantage;
}

int CombatDialog::calculateDefenderAdvantage() const
{
    int advantage = 0;

    // Count catapults in defending troops
    for (GamePiece *piece : m_defendingTroopButtons.values()) {
        if (piece && piece->getType() == GamePiece::Type::Catapult) {
            advantage++;
        }
    }

    // Check for walled city (fortified city) in defending territory
    if (m_mapWidget && m_defendingPlayer) {
        City *city = m_defendingPlayer->getCityAtTerritory(m_combatTerritoryName);
        qDebug() << "Checking for city at territory" << m_combatTerritoryName;
        qDebug() << "City found:" << (city != nullptr);
        if (city) {
            qDebug() << "City is fortified:" << city->isFortified();
            if (city->isFortified()) {
                advantage++;
                qDebug() << "Adding +1 advantage for walled city";
            }
        }
    }

    return advantage;
}

int CombatDialog::getNetAdvantage(bool forAttacker) const
{
    int attackerAdv = calculateAttackerAdvantage();
    int defenderAdv = calculateDefenderAdvantage();
    int difference = attackerAdv - defenderAdv;

    if (forAttacker) {
        return (difference > 0) ? difference : 0;  // Only positive for attacker
    } else {
        return (difference < 0) ? -difference : 0;  // Only positive for defender
    }
}

void CombatDialog::updateAdvantageDisplay()
{
    int attackerNetAdv = getNetAdvantage(true);
    int defenderNetAdv = getNetAdvantage(false);

    qDebug() << "updateAdvantageDisplay - Attacker net advantage:" << attackerNetAdv;
    qDebug() << "updateAdvantageDisplay - Defender net advantage:" << defenderNetAdv;

    // Update attacking header
    if (m_attackingHeader) {
        QString headerText = QString("Player %1").arg(m_attackingPlayer->getId());
        if (attackerNetAdv > 0) {
            headerText += QString(" (+%1)").arg(attackerNetAdv);
        }
        m_attackingHeader->setText(headerText);
    }

    // Update defending header
    if (m_defendingHeader) {
        QString headerText = QString("Player %1").arg(m_defendingPlayer->getId());
        if (defenderNetAdv > 0) {
            headerText += QString(" (+%1)").arg(defenderNetAdv);
        }
        m_defendingHeader->setText(headerText);
    }

    // Update win probability display
    updateWinProbabilityDisplay();
}

bool CombatDialog::resolveAttack(GamePiece::Type targetType, int attackerAdvantage, int dieRoll)
{
    // Use provided die roll instead of generating one
    int modifiedRoll = dieRoll + attackerAdvantage;

    qDebug() << "Roll:" << dieRoll << "+ Advantage:" << attackerAdvantage << "= Total:" << modifiedRoll;

    // Determine hit threshold based on target type
    int hitThreshold;
    if (targetType == GamePiece::Type::Infantry) {
        hitThreshold = 4;
    } else if (targetType == GamePiece::Type::Cavalry) {
        hitThreshold = 5;
    } else if (targetType == GamePiece::Type::Catapult) {
        hitThreshold = 6;
    } else {
        return false;  // Leaders can't be targeted
    }

    bool isHit = (modifiedRoll >= hitThreshold);
    qDebug() << "Target type:" << (int)targetType << "Threshold:" << hitThreshold << "Hit:" << isHit;

    return isHit;
}

void CombatDialog::removeTroopButton(QPushButton *button)
{
    if (!button) return;

    // Remove from tracking maps
    m_attackingTroopButtons.remove(button);
    m_defendingTroopButtons.remove(button);

    // Hide and delete the button
    button->setVisible(false);
    button->deleteLater();
}

bool CombatDialog::checkCombatEnd()
{
    // Convert territory name to position for piece operations (temporary until GamePiece uses territory names)
    Position combatPosition = m_mapWidget->territoryNameToPosition(m_combatTerritoryName);

    qDebug() << "checkCombatEnd called";
    bool attackerHasTroops = !m_attackingTroopButtons.isEmpty();
    bool defenderHasTroops = !m_defendingTroopButtons.isEmpty();

    // Check if this is sea combat - galleys only count in sea combat
    // Per rules: "Galleys on shore which brought land units into a province never count for land combat purposes"
    bool isSeaCombat = m_mapWidget->getGraph() && m_mapWidget->getGraph()->isSeaTerritory(m_combatTerritoryName);

    // Galleys only matter for sea combat - in land combat, beached galleys don't participate
    bool attackerHasGalleys = isSeaCombat && !m_attackingGalleyButtons.isEmpty();
    bool defenderHasGalleys = isSeaCombat && !m_defendingGalleyButtons.isEmpty();

    qDebug() << "Attacker has troops:" << attackerHasTroops << "galleys:" << attackerHasGalleys << "(sea combat:" << isSeaCombat << ")";
    qDebug() << "Defender has troops:" << defenderHasTroops << "galleys:" << defenderHasGalleys;

    // Defender is only defeated when they have no troops AND no galleys (galleys only count in sea combat)
    // In land combat, defender is defeated when they have no troops - galleys don't protect them
    if (!defenderHasTroops && !defenderHasGalleys) {
        qDebug() << "Defender defeated - processing victory";
        GAME_LOG.logCombatEnd(m_combatTerritoryName,
                              QString("Player %1 (attacker)").arg(m_attackingPlayer->getId()));

        // Remove all defeated defending troops first
        qDebug() << "Attacker wins - removing all defeated defending troops";

        // Remove all defeated troops (they were already eliminated during combat)
        QList<GamePiece*> defeatedTroops;

        // Get infantry at combat position
        for (InfantryPiece *infantry : m_defendingPlayer->getInfantry()) {
            if (infantry && infantry->getTerritoryName() == m_combatTerritoryName) {
                defeatedTroops.append(infantry);
            }
        }

        // Get cavalry at combat position
        for (CavalryPiece *cavalry : m_defendingPlayer->getCavalry()) {
            if (cavalry && cavalry->getTerritoryName() == m_combatTerritoryName) {
                defeatedTroops.append(cavalry);
            }
        }

        // Get catapults at combat position
        for (CatapultPiece *catapult : m_defendingPlayer->getCatapults()) {
            if (catapult && catapult->getTerritoryName() == m_combatTerritoryName) {
                defeatedTroops.append(catapult);
            }
        }

        // Remove and delete all defeated troops
        for (GamePiece *troop : defeatedTroops) {
            GamePiece::Type type = troop->getType();
            if (type == GamePiece::Type::Infantry) {
                m_defendingPlayer->removeInfantry(static_cast<InfantryPiece*>(troop));
            } else if (type == GamePiece::Type::Cavalry) {
                m_defendingPlayer->removeCavalry(static_cast<CavalryPiece*>(troop));
            } else if (type == GamePiece::Type::Catapult) {
                m_defendingPlayer->removeCatapult(static_cast<CatapultPiece*>(troop));
            }
            m_mapWidget->explodePiece(troop);
            troop->deleteLater();
        }
        qDebug() << "Removed" << defeatedTroops.size() << "defeated troops";

        // Check for defeated Caesar first - this is a complete takeover!
        QList<CaesarPiece*> defeatedCaesars;
        const QList<CaesarPiece*> &defendingCaesars = m_defendingPlayer->getCaesars();
        for (CaesarPiece *caesar : defendingCaesars) {
            if (caesar && caesar->getTerritoryName() == m_combatTerritoryName) {
                defeatedCaesars.append(caesar);
            }
        }

        // If Caesar was defeated, complete takeover occurs
        if (!defeatedCaesars.isEmpty() && !m_quickBattleMode) {
            qDebug() << "Caesar captured! Complete takeover initiated.";

            QMessageBox captureMsg(this);
            captureMsg.setWindowTitle("Caesar Killed!");
            captureMsg.setText(QString("Player %1's Caesar has been killed by Player %2!\n\n"
                        "Player %2 takes over ALL of Player %1's:\n"
                        "• Territories\n"
                        "• Cities\n"
                        "• Pieces (except Caesar)\n"
                        "• Money + 100 talent bonus")
                .arg(m_defendingPlayer->getId())
                .arg(m_attackingPlayer->getId()));
            captureMsg.setIconPixmap(VoxelIcons::dialogPixmap(":/images/deadIcon.png"));
            if (m_attackerIsAI && m_defenderIsAI) {
                QTimer::singleShot(2000, &captureMsg, &QMessageBox::accept);
            }
            captureMsg.exec();

            // Transfer all money + 100 bonus
            int capturedMoney = m_defendingPlayer->getWallet();
            m_defendingPlayer->spendMoney(capturedMoney);  // Take all money
            m_attackingPlayer->addMoney(capturedMoney + 100);  // Add money + bonus

            // Transfer all territories
            QList<QString> territories = m_defendingPlayer->getOwnedTerritories();
            for (const QString &territory : territories) {
                m_defendingPlayer->unclaimTerritory(territory);
                m_attackingPlayer->claimTerritory(territory);
            }

            // Transfer all cities
            QList<City*> cities = m_defendingPlayer->getCities();
            for (City *city : cities) {
                m_defendingPlayer->removeCity(city);
                city->setOwner(m_attackingPlayer->getId());
                m_attackingPlayer->addCity(city);
            }

            // Roads are now computed on-the-fly from city positions - no transfer needed

            // Transfer all generals (they become active generals of the winner)
            QList<GeneralPiece*> generals = m_defendingPlayer->getGenerals();
            for (GeneralPiece *general : generals) {
                m_defendingPlayer->removeGeneral(general);
                general->setPlayer(m_attackingPlayer->getId());
                general->setParent(m_attackingPlayer);
                m_attackingPlayer->addGeneral(general);
            }

            // Transfer captured generals
            QList<GeneralPiece*> capturedGenerals = m_defendingPlayer->getCapturedGenerals();
            for (GeneralPiece *general : capturedGenerals) {
                m_defendingPlayer->removeCapturedGeneral(general);

                // Check if this general originally belonged to the attacker (winner)
                if (general->getPlayer() == m_attackingPlayer->getId()) {
                    // Return to original owner as active general
                    general->clearCaptured();
                    general->setParent(m_attackingPlayer);
                    m_attackingPlayer->addGeneral(general);
                } else {
                    // Transfer as captured general to winner
                    general->setCapturedBy(m_attackingPlayer->getId());
                    general->setParent(m_attackingPlayer);
                    m_attackingPlayer->addCapturedGeneral(general);
                }
            }

            // Transfer all troops
            // Infantry
            QList<InfantryPiece*> infantry = m_defendingPlayer->getInfantry();
            for (InfantryPiece *inf : infantry) {
                m_defendingPlayer->removeInfantry(inf);
                inf->setPlayer(m_attackingPlayer->getId());
                inf->setParent(m_attackingPlayer);
                m_attackingPlayer->addInfantry(inf);
            }

            // Cavalry
            QList<CavalryPiece*> cavalry = m_defendingPlayer->getCavalry();
            for (CavalryPiece *cav : cavalry) {
                m_defendingPlayer->removeCavalry(cav);
                cav->setPlayer(m_attackingPlayer->getId());
                cav->setParent(m_attackingPlayer);
                m_attackingPlayer->addCavalry(cav);
            }

            // Catapults
            QList<CatapultPiece*> catapults = m_defendingPlayer->getCatapults();
            for (CatapultPiece *cat : catapults) {
                m_defendingPlayer->removeCatapult(cat);
                cat->setPlayer(m_attackingPlayer->getId());
                cat->setParent(m_attackingPlayer);
                m_attackingPlayer->addCatapult(cat);
            }

            // Galleys
            QList<GalleyPiece*> galleys = m_defendingPlayer->getGalleys();
            for (GalleyPiece *galley : galleys) {
                m_defendingPlayer->removeGalley(galley);
                galley->setPlayer(m_attackingPlayer->getId());
                galley->setParent(m_attackingPlayer);
                m_attackingPlayer->addGalley(galley);
            }

            // Kill all defeated Caesars
            for (CaesarPiece *caesar : defeatedCaesars) {
                m_defendingPlayer->removeCaesar(caesar);
                m_mapWidget->explodePiece(caesar);
                caesar->deleteLater();
            }

            QMessageBox eliminationMsg(this);
            eliminationMsg.setWindowTitle("Complete Takeover");
            eliminationMsg.setText(QString("Player %1 has been eliminated!\n\n"
                        "Player %2 gained:\n"
                        "• %3 territories\n"
                        "• %4 cities\n"
                        "• %5 generals\n"
                        "• %6 troops\n"
                        "• %7 talents")
                .arg(m_defendingPlayer->getId())
                .arg(m_attackingPlayer->getId())
                .arg(territories.size())
                .arg(cities.size())
                .arg(generals.size())
                .arg(infantry.size() + cavalry.size() + catapults.size() + galleys.size())
                .arg(capturedMoney + 100));
            eliminationMsg.setIconPixmap(VoxelIcons::dialogPixmap(":/images/captureIcon.png"));
            eliminationMsg.setStandardButtons(QMessageBox::Ok);
            if (m_attackerIsAI && m_defenderIsAI) {
                QTimer::singleShot(2000, &eliminationMsg, &QMessageBox::accept);
            }
            eliminationMsg.exec();

            accept();
            return true;
        }

        // Handle defeated generals (only if no Caesar was captured)
        QList<GeneralPiece*> defeatedGenerals;

        // Get fresh list of generals from the defending player (still at this position)
        qDebug() << "Collecting defeated generals";
        const QList<GeneralPiece*> &defendingGenerals = m_defendingPlayer->getGenerals();
        for (GeneralPiece *general : defendingGenerals) {
            if (general && general->getTerritoryName() == m_combatTerritoryName) {
                defeatedGenerals.append(general);
            }
        }

        // Process each defeated general
        for (GeneralPiece *general : defeatedGenerals) {
            qDebug() << "Processing defeated general" << general->getPlayer() << "#" << general->getNumber();

            bool aiDecides = m_attackerIsAI;  // Attacker wins, so attacker decides
            QMessageBox::StandardButton choice;

            if (aiDecides) {
                // AI always captures (more strategic value)
                choice = QMessageBox::Yes;

                // Show brief notification
                QMessageBox msgBox(this);
                msgBox.setWindowTitle("AI Capturing General");
                msgBox.setText(QString("Defender's General %1 #%2 has been defeated.\n\nAI chooses to capture.")
                    .arg(general->getPlayer())
                    .arg(general->getNumber()));
                msgBox.setIconPixmap(VoxelIcons::dialogPixmap(":/images/captureIcon.png"));
                msgBox.addButton(QMessageBox::Ok);
                QTimer::singleShot(1500, &msgBox, &QMessageBox::accept);
                msgBox.exec();
            } else {
                QMessageBox msgBox(this);
                msgBox.setWindowTitle("Capture or Kill General?");
                msgBox.setText(QString("Defender's General %1 #%2 has been defeated.\n\nDo you want to capture this general?")
                    .arg(general->getPlayer())
                    .arg(general->getNumber()));
                msgBox.setIconPixmap(VoxelIcons::dialogPixmap(":/images/captureIcon.png"));
                QPushButton *captureButton = msgBox.addButton("Capture", QMessageBox::YesRole);
                msgBox.addButton("Kill", QMessageBox::NoRole);
                msgBox.exec();

                choice = (msgBox.clickedButton() == captureButton)
                    ? QMessageBox::Yes : QMessageBox::No;
            }

            if (choice == QMessageBox::Yes) {
                qDebug() << "Capturing general";
                // Capture the general
                // Remove from defender's generals list first
                m_defendingPlayer->removeGeneral(general);
                // Mark as captured
                general->setCapturedBy(m_attackingPlayer->getId());
                // Territory name already set correctly
                // Add to attacker's captured list
                m_attackingPlayer->addCapturedGeneral(general);
                qDebug() << "General captured successfully";
            } else {
                qDebug() << "Killing general";
                // Kill the general - remove and delete later
                m_defendingPlayer->removeGeneral(general);
                m_mapWidget->explodePiece(general);
                general->deleteLater();
                qDebug() << "General killed successfully";
            }
        }

        // Transfer territory ownership (but not for sea territories)
        QString territoryName = m_combatTerritoryName;
        bool isSea = m_mapWidget->getGraph() && m_mapWidget->getGraph()->isSeaTerritory(territoryName);

        if (!isSea) {
            // Remove territory from defender
            m_defendingPlayer->unclaimTerritory(territoryName);

            // Add territory to attacker
            m_attackingPlayer->claimTerritory(territoryName);
        }

        // Transfer any cities at this territory from defender to attacker
        // Note: Roads are computed on-the-fly from city positions, so no road cleanup needed
        City *city = m_defendingPlayer->getCityAtTerritory(m_combatTerritoryName);
        if (city) {
            // Remove city from defender
            m_defendingPlayer->removeCity(city);
            // Change ownership to attacker
            city->setOwner(m_attackingPlayer->getId());
            // Add to attacker
            m_attackingPlayer->addCity(city);
        }

        // Surviving attacking troops already have their territory name set correctly

        // Attacking leaders (generals, caesars, galleys) already have their territory names set correctly

        QString conquestMessage = QString("Attacker Wins!\n\nTerritory %1 has been conquered by Player %2!")
                .arg(territoryName)
                .arg(m_attackingPlayer->getId());

        if (city) {
            conquestMessage += QString("\n\n%1 has been captured!")
                .arg(city->isFortified() ? "Walled City" : "City");
        }

        QMessageBox attackerWinsMsg(this);
        attackerWinsMsg.setWindowTitle("Combat Over");
        attackerWinsMsg.setText(conquestMessage);
        attackerWinsMsg.setIconPixmap(VoxelIcons::dialogPixmap(":/images/victoryIcon.png"));
        attackerWinsMsg.setStandardButtons(QMessageBox::Ok);
        if (m_attackerIsAI && m_defenderIsAI) {
            QTimer::singleShot(1500, &attackerWinsMsg, &QMessageBox::accept);
        }
        attackerWinsMsg.exec();

        // In land combat, destroy all docked galleys belonging to the losing side (defender)
        // Note: combatPos and isSea already declared above at line 1616-1617
        if (!isSea) {
            // This is land combat - destroy all defending galleys at this location
            QList<GalleyPiece*> defeatedGalleys;
            for (GalleyPiece *galley : m_defendingPlayer->getGalleys()) {
                if (galley && galley->getTerritoryName() == m_combatTerritoryName) {
                    defeatedGalleys.append(galley);
                }
            }
            for (GalleyPiece *galley : defeatedGalleys) {
                qDebug() << "Destroying docked galley" << galley->getSerialNumber() << "- losing side in land combat";
                m_defendingPlayer->removeGalley(galley);
                m_mapWidget->explodePiece(galley);
                galley->deleteLater();
            }
            if (!defeatedGalleys.isEmpty()) {
                qDebug() << "Destroyed" << defeatedGalleys.size() << "docked galleys";
            }
        }

        m_combatResult = CombatResult::AttackerWins;
        accept();
        return true;
    }

    // Attacker is only defeated when they have no troops AND no galleys
    if (!attackerHasTroops && !attackerHasGalleys) {
        // Defender wins - remove all defeated attacking troops first
        qDebug() << "Defender wins - removing all defeated attacking troops";
        GAME_LOG.logCombatEnd(m_combatTerritoryName,
                              QString("Player %1 (defender)").arg(m_defendingPlayer->getId()));

        // Remove all defeated troops (they were already eliminated during combat)
        // We need to check fresh lists from the player since m_attackingTroopButtons may be stale
        QList<GamePiece*> defeatedTroops;

        // Get infantry at combat position
        for (InfantryPiece *infantry : m_attackingPlayer->getInfantry()) {
            if (infantry && infantry->getTerritoryName() == m_combatTerritoryName) {
                defeatedTroops.append(infantry);
            }
        }

        // Get cavalry at combat position
        for (CavalryPiece *cavalry : m_attackingPlayer->getCavalry()) {
            if (cavalry && cavalry->getTerritoryName() == m_combatTerritoryName) {
                defeatedTroops.append(cavalry);
            }
        }

        // Get catapults at combat position
        for (CatapultPiece *catapult : m_attackingPlayer->getCatapults()) {
            if (catapult && catapult->getTerritoryName() == m_combatTerritoryName) {
                defeatedTroops.append(catapult);
            }
        }

        // Remove and delete all defeated troops
        for (GamePiece *troop : defeatedTroops) {
            GamePiece::Type type = troop->getType();
            if (type == GamePiece::Type::Infantry) {
                m_attackingPlayer->removeInfantry(static_cast<InfantryPiece*>(troop));
            } else if (type == GamePiece::Type::Cavalry) {
                m_attackingPlayer->removeCavalry(static_cast<CavalryPiece*>(troop));
            } else if (type == GamePiece::Type::Catapult) {
                m_attackingPlayer->removeCatapult(static_cast<CatapultPiece*>(troop));
            }
            m_mapWidget->explodePiece(troop);
            troop->deleteLater();
        }
        qDebug() << "Removed" << defeatedTroops.size() << "defeated troops";

        // Check for defeated Caesar first - this is a complete takeover!
        QList<CaesarPiece*> defeatedCaesars;
        const QList<CaesarPiece*> &attackingCaesars = m_attackingPlayer->getCaesars();
        for (CaesarPiece *caesar : attackingCaesars) {
            if (caesar && caesar->getTerritoryName() == m_combatTerritoryName) {
                defeatedCaesars.append(caesar);
            }
        }

        // If Caesar was defeated, complete takeover occurs
        if (!defeatedCaesars.isEmpty()) {
            qDebug() << "Caesar captured! Complete takeover initiated.";

            QMessageBox captureMsg(this);
            captureMsg.setWindowTitle("Caesar Killed!");
            captureMsg.setText(QString("Player %1's Caesar has been killed by Player %2!\n\n"
                        "Player %2 takes over ALL of Player %1's:\n"
                        "• Territories\n"
                        "• Cities\n"
                        "• Pieces (except Caesar)\n"
                        "• Money + 100 talent bonus")
                .arg(m_attackingPlayer->getId())
                .arg(m_defendingPlayer->getId()));
            captureMsg.setIconPixmap(VoxelIcons::dialogPixmap(":/images/deadIcon.png"));
            if (m_attackerIsAI && m_defenderIsAI) {
                QTimer::singleShot(2000, &captureMsg, &QMessageBox::accept);
            }
            captureMsg.exec();

            // Transfer all money + 100 bonus
            int capturedMoney = m_attackingPlayer->getWallet();
            m_attackingPlayer->spendMoney(capturedMoney);  // Take all money
            m_defendingPlayer->addMoney(capturedMoney + 100);  // Add money + bonus

            // Transfer all territories
            QList<QString> territories = m_attackingPlayer->getOwnedTerritories();
            for (const QString &territory : territories) {
                m_attackingPlayer->unclaimTerritory(territory);
                m_defendingPlayer->claimTerritory(territory);
            }

            // Transfer all cities
            QList<City*> cities = m_attackingPlayer->getCities();
            for (City *city : cities) {
                m_attackingPlayer->removeCity(city);
                city->setOwner(m_defendingPlayer->getId());
                m_defendingPlayer->addCity(city);
            }

            // Transfer all generals (they become active generals of the winner)
            QList<GeneralPiece*> generals = m_attackingPlayer->getGenerals();
            for (GeneralPiece *general : generals) {
                m_attackingPlayer->removeGeneral(general);
                general->setPlayer(m_defendingPlayer->getId());
                general->setParent(m_defendingPlayer);
                m_defendingPlayer->addGeneral(general);
            }

            // Transfer captured generals
            QList<GeneralPiece*> capturedGenerals = m_attackingPlayer->getCapturedGenerals();
            for (GeneralPiece *general : capturedGenerals) {
                m_attackingPlayer->removeCapturedGeneral(general);

                // Check if this general originally belonged to the defender (winner)
                if (general->getPlayer() == m_defendingPlayer->getId()) {
                    // Return to original owner as active general
                    general->clearCaptured();
                    general->setParent(m_defendingPlayer);
                    m_defendingPlayer->addGeneral(general);
                } else {
                    // Transfer as captured general to winner
                    general->setCapturedBy(m_defendingPlayer->getId());
                    general->setParent(m_defendingPlayer);
                    m_defendingPlayer->addCapturedGeneral(general);
                }
            }

            // Transfer all troops
            // Infantry
            QList<InfantryPiece*> infantry = m_attackingPlayer->getInfantry();
            for (InfantryPiece *inf : infantry) {
                m_attackingPlayer->removeInfantry(inf);
                inf->setPlayer(m_defendingPlayer->getId());
                inf->setParent(m_defendingPlayer);
                m_defendingPlayer->addInfantry(inf);
            }

            // Cavalry
            QList<CavalryPiece*> cavalry = m_attackingPlayer->getCavalry();
            for (CavalryPiece *cav : cavalry) {
                m_attackingPlayer->removeCavalry(cav);
                cav->setPlayer(m_defendingPlayer->getId());
                cav->setParent(m_defendingPlayer);
                m_defendingPlayer->addCavalry(cav);
            }

            // Catapults
            QList<CatapultPiece*> catapults = m_attackingPlayer->getCatapults();
            for (CatapultPiece *cat : catapults) {
                m_attackingPlayer->removeCatapult(cat);
                cat->setPlayer(m_defendingPlayer->getId());
                cat->setParent(m_defendingPlayer);
                m_defendingPlayer->addCatapult(cat);
            }

            // Galleys
            QList<GalleyPiece*> galleys = m_attackingPlayer->getGalleys();
            for (GalleyPiece *galley : galleys) {
                m_attackingPlayer->removeGalley(galley);
                galley->setPlayer(m_defendingPlayer->getId());
                galley->setParent(m_defendingPlayer);
                m_defendingPlayer->addGalley(galley);
            }

            // Kill all defeated Caesars
            for (CaesarPiece *caesar : defeatedCaesars) {
                m_attackingPlayer->removeCaesar(caesar);
                m_mapWidget->explodePiece(caesar);
                caesar->deleteLater();
            }

            QMessageBox takeoverMsg(this);
            takeoverMsg.setWindowTitle("Complete Takeover");
            takeoverMsg.setText(QString("Player %1 has been eliminated!\n\n"
                        "Player %2 gained:\n"
                        "• %3 territories\n"
                        "• %4 cities\n"
                        "• %5 generals\n"
                        "• %6 troops\n"
                        "• %7 talents")
                .arg(m_attackingPlayer->getId())
                .arg(m_defendingPlayer->getId())
                .arg(territories.size())
                .arg(cities.size())
                .arg(generals.size())
                .arg(infantry.size() + cavalry.size() + catapults.size() + galleys.size())
                .arg(capturedMoney + 100));
            takeoverMsg.setIconPixmap(VoxelIcons::dialogPixmap(":/images/captureIcon.png"));
            if (m_attackerIsAI && m_defenderIsAI) {
                QTimer::singleShot(2000, &takeoverMsg, &QMessageBox::accept);
            }
            takeoverMsg.exec();

            accept();
            return true;
        }

        // Handle defeated generals (only if no Caesar was captured)
        QList<GeneralPiece*> defeatedGenerals;

        // Get fresh list of generals from the attacking player (still at this position)
        qDebug() << "Collecting defeated generals";
        const QList<GeneralPiece*> &attackingGenerals = m_attackingPlayer->getGenerals();
        for (GeneralPiece *general : attackingGenerals) {
            if (general && general->getTerritoryName() == m_combatTerritoryName) {
                defeatedGenerals.append(general);
            }
        }

        // Process each defeated general
        for (GeneralPiece *general : defeatedGenerals) {
            qDebug() << "Processing defeated general" << general->getPlayer() << "#" << general->getNumber();

            bool aiDecides = m_defenderIsAI;  // Defender wins, so defender decides
            QMessageBox::StandardButton choice;

            if (aiDecides) {
                // AI always captures (more strategic value)
                choice = QMessageBox::Yes;

                // Show brief notification
                QMessageBox msgBox(this);
                msgBox.setWindowTitle("AI Capturing General");
                msgBox.setText(QString("Attacker's General %1 #%2 has been defeated.\n\nAI chooses to capture.")
                    .arg(general->getPlayer())
                    .arg(general->getNumber()));
                msgBox.setIconPixmap(VoxelIcons::dialogPixmap(":/images/captureIcon.png"));
                msgBox.addButton(QMessageBox::Ok);
                QTimer::singleShot(1500, &msgBox, &QMessageBox::accept);
                msgBox.exec();
            } else {
                QMessageBox msgBox(this);
                msgBox.setWindowTitle("Capture or Kill General?");
                msgBox.setText(QString("Attacker's General %1 #%2 has been defeated.\n\nDo you want to capture this general?")
                    .arg(general->getPlayer())
                    .arg(general->getNumber()));
                msgBox.setIconPixmap(VoxelIcons::dialogPixmap(":/images/captureIcon.png"));
                QPushButton *captureButton = msgBox.addButton("Capture", QMessageBox::YesRole);
                msgBox.addButton("Kill", QMessageBox::NoRole);
                msgBox.exec();

                choice = (msgBox.clickedButton() == captureButton)
                    ? QMessageBox::Yes : QMessageBox::No;
            }

            if (choice == QMessageBox::Yes) {
                qDebug() << "Capturing general";
                // Capture the general
                // Remove from attacker's generals list first
                m_attackingPlayer->removeGeneral(general);
                // Mark as captured
                general->setCapturedBy(m_defendingPlayer->getId());
                // Territory name already set correctly
                // Add to defender's captured list
                m_defendingPlayer->addCapturedGeneral(general);
                qDebug() << "General captured successfully";
            } else {
                qDebug() << "Killing general";
                // Kill the general - remove and delete later
                m_attackingPlayer->removeGeneral(general);
                m_mapWidget->explodePiece(general);
                general->deleteLater();
                qDebug() << "General killed successfully";
            }
        }

        // Unclaim the combat territory from the attacker (they lost and have no troops here)
        if (m_attackingPlayer->ownsTerritory(m_combatTerritoryName)) {
            qDebug() << "Unclaiming territory" << m_combatTerritoryName << "from defeated attacker" << m_attackingPlayer->getId();
            m_attackingPlayer->unclaimTerritory(m_combatTerritoryName);
        }

        // In land combat, destroy all docked galleys belonging to the losing side (attacker)
        bool isSea = m_mapWidget->getGraph() && m_mapWidget->getGraph()->isSeaTerritory(m_combatTerritoryName);
        if (!isSea) {
            // This is land combat - destroy all attacking galleys at this location
            QList<GalleyPiece*> defeatedGalleys;
            for (GalleyPiece *galley : m_attackingPlayer->getGalleys()) {
                if (galley && galley->getTerritoryName() == m_combatTerritoryName) {
                    defeatedGalleys.append(galley);
                }
            }
            for (GalleyPiece *galley : defeatedGalleys) {
                qDebug() << "Destroying docked galley" << galley->getSerialNumber() << "- losing side in land combat";
                m_attackingPlayer->removeGalley(galley);
                m_mapWidget->explodePiece(galley);
                galley->deleteLater();
            }
            if (!defeatedGalleys.isEmpty()) {
                qDebug() << "Destroyed" << defeatedGalleys.size() << "docked galleys";
            }
        }

        QMessageBox defenderWinsMsg(this);
        defenderWinsMsg.setWindowTitle("Combat Over");
        defenderWinsMsg.setText("Defender Wins! Territory successfully defended.");
        defenderWinsMsg.setIconPixmap(VoxelIcons::dialogPixmap(":/images/deadIcon.png"));
        defenderWinsMsg.setStandardButtons(QMessageBox::Ok);
        if (m_attackerIsAI && m_defenderIsAI) {
            QTimer::singleShot(1500, &defenderWinsMsg, &QMessageBox::accept);
        }
        defenderWinsMsg.exec();

        m_combatResult = CombatResult::DefenderWins;
        accept();
        return true;
    }

    return false;
}

QColor CombatDialog::getTroopColor(GamePiece::Type type) const
{
    switch (type) {
    case GamePiece::Type::Infantry:
        return QColor(144, 238, 144);  // Light green
    case GamePiece::Type::Cavalry:
        return QColor(173, 216, 230);  // Light blue
    case GamePiece::Type::Catapult:
        return QColor(255, 182, 193);  // Light pink
    default:
        return QColor(Qt::white);
    }
}

void CombatDialog::done(int result)
{
    // Hide the rolling die widget before closing
    if (m_rollingDie) {
        m_rollingDie->hide();
    }

    // Animate map back out to normal zoom. If another combat follows immediately,
    // its zoomToTerritory() interrupts this and pans straight to the next territory.
    m_mapWidget->animateResetView();

    QDialog::done(result);
}

void CombatDialog::updateWinProbabilityDisplay()
{
    // Count troops from button maps (reflects current state after casualties)
    ArmyComposition attacker;
    ArmyComposition defender;

    for (GamePiece *piece : m_attackingTroopButtons.values()) {
        if (!piece) continue;
        switch (piece->getType()) {
            case GamePiece::Type::Infantry: attacker.infantry++; break;
            case GamePiece::Type::Cavalry: attacker.cavalry++; break;
            case GamePiece::Type::Catapult: attacker.catapults++; break;
            default: break;
        }
    }

    for (GamePiece *piece : m_defendingTroopButtons.values()) {
        if (!piece) continue;
        switch (piece->getType()) {
            case GamePiece::Type::Infantry: defender.infantry++; break;
            case GamePiece::Type::Cavalry: defender.cavalry++; break;
            case GamePiece::Type::Catapult: defender.catapults++; break;
            default: break;
        }
    }

    // Count galleys from galley button maps
    attacker.galleys = m_attackingGalleyButtons.size();
    defender.galleys = m_defendingGalleyButtons.size();

    // Set up terrain
    CombatTerrain terrain;
    terrain.territoryName = m_combatTerritoryName;
    terrain.defenderHasFortifiedCity = false;
    terrain.isSeaCombat = false;

    // Check if this is sea combat
    if (m_mapWidget && m_mapWidget->getGraph()) {
        terrain.isSeaCombat = m_mapWidget->getGraph()->isSeaTerritory(m_combatTerritoryName);
    }

    // Check for fortified city
    if (m_mapWidget && m_defendingPlayer) {
        City *city = m_defendingPlayer->getCityAtTerritory(m_combatTerritoryName);
        if (city && city->isFortified()) {
            terrain.defenderHasFortifiedCity = true;
        }
    }

    // Initialize simulator and calculate probabilities
    m_combatSimulator.initializeBattle(attacker, defender, terrain);
    CombatProbability prob = m_combatSimulator.calculateWinProbability(1000);

    // Update labels
    if (m_attackerOddsLabel) {
        int attackerPct = qRound(prob.attackerWinChance * 100);
        m_attackerOddsLabel->setText(QString("Win: %1%").arg(attackerPct));

        // Color based on probability
        if (attackerPct >= 60) {
            m_attackerOddsLabel->setStyleSheet("font-size: 10pt; color: #006400; font-weight: bold;");  // Dark green
        } else if (attackerPct >= 40) {
            m_attackerOddsLabel->setStyleSheet("font-size: 10pt; color: #B8860B;");  // Dark goldenrod
        } else {
            m_attackerOddsLabel->setStyleSheet("font-size: 10pt; color: #8B0000;");  // Dark red
        }
    }

    if (m_defenderOddsLabel) {
        int defenderPct = qRound(prob.defenderWinChance * 100);
        m_defenderOddsLabel->setText(QString("Win: %1%").arg(defenderPct));

        // Color based on probability
        if (defenderPct >= 60) {
            m_defenderOddsLabel->setStyleSheet("font-size: 10pt; color: #006400; font-weight: bold;");  // Dark green
        } else if (defenderPct >= 40) {
            m_defenderOddsLabel->setStyleSheet("font-size: 10pt; color: #B8860B;");  // Dark goldenrod
        } else {
            m_defenderOddsLabel->setStyleSheet("font-size: 10pt; color: #8B0000;");  // Dark red
        }
    }
}
