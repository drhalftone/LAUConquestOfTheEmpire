#include "headlessgame.h"

#include "building.h"
#include "combatsimulator.h"
#include "gamepiece.h"
#include "mapgraph.h"
#include "player.h"

#include <QMap>
#include <QSet>
#include <QTextStream>
#include <QtEndian>
#include <algorithm>
#include <cstdlib>

// Rules re-implemented here, and where they come from:
//   setup .................. main.cpp (home provinces, A..F turn order), Player ctor
//   AI movement loop ....... AIPlayer::executeMovementPhaseRiskBased (aiplayer.cpp:388-1182)
//   legion choice .......... AIPlayer::decideLegionComposition (aiplayer.cpp:1853-2241)
//   leader moves ........... PlayerInfoWidget::moveLeaderToTerritory / getMovesForLeader
//   combat ................. PlayerInfoWidget::onEndTurnClicked + CombatDialog
//   taxes/inflation/buying . PlayerInfoWidget::onEndTurnClicked + PurchaseDialog
//
// Deliberate differences from the UI code (bugs that would hang or corrupt a headless run):
//   * A fight where neither side has troops is skipped (the UI hangs in AI-vs-AI).
//   * An attacker with no troops in the fight loses (the UI wrongly lets it win).
//   * A won territory is taken from whoever owns it, so it never has two owners.
//   * A purchase the AI cannot afford is skipped (the UI dialog never closes).
//   * Legions are capped at 6 troops, and Caesar never enters a sea (no galleys here).

namespace {

const QStringList kHomeProvinces = {"Macedonia", "Galatia", "Egyptus", "Numidia", "Hispania", "Italia"};
constexpr int kMaxMoveIterations = 200;   // safety cap on the per-turn movement loop
constexpr int kMaxLegion = 6;             // TroopSelectionDialog::MAX_LEGION_SIZE
constexpr double kRetreatBelow = 0.20;    // CombatDialog AI retreat threshold
constexpr int kInfantrySupply = 60, kCavalrySupply = 30, kCatapultSupply = 20;
constexpr int kInfantryCost = 10, kCavalryCost = 20, kCatapultCost = 30;
constexpr int kCityCost = 30, kFortificationCost = 20;

bool isTroop(const GamePiece *piece)
{
    const GamePiece::Type t = piece->getType();
    return t == GamePiece::Type::Infantry || t == GamePiece::Type::Cavalry || t == GamePiece::Type::Catapult;
}

bool isLeader(const GamePiece *piece)
{
    return piece->getType() == GamePiece::Type::Caesar || piece->getType() == GamePiece::Type::General;
}

QList<int> legionOf(const GamePiece *leader)
{
    if (leader->getType() == GamePiece::Type::Caesar) return static_cast<const CaesarPiece*>(leader)->getLegion();
    if (leader->getType() == GamePiece::Type::General) return static_cast<const GeneralPiece*>(leader)->getLegion();
    return {};
}

void setLegionOf(GamePiece *leader, const QList<int> &legion)
{
    if (leader->getType() == GamePiece::Type::Caesar) static_cast<CaesarPiece*>(leader)->setLegion(legion);
    else if (leader->getType() == GamePiece::Type::General) static_cast<GeneralPiece*>(leader)->setLegion(legion);
}

void setLastTerritoryOf(GamePiece *leader, const QString &territory)
{
    if (leader->getType() == GamePiece::Type::Caesar) static_cast<CaesarPiece*>(leader)->setLastTerritoryName(territory);
    else if (leader->getType() == GamePiece::Type::General) static_cast<GeneralPiece*>(leader)->setLastTerritoryName(territory);
}

QString lastTerritoryOf(const GamePiece *leader)
{
    if (leader->getType() == GamePiece::Type::Caesar) return static_cast<const CaesarPiece*>(leader)->getLastTerritoryName();
    if (leader->getType() == GamePiece::Type::General) return static_cast<const GeneralPiece*>(leader)->getLastTerritoryName();
    return {};
}

QList<GamePiece*> troopsAt(const Player *p, const QString &territory)
{
    QList<GamePiece*> troops;
    for (InfantryPiece *x : p->getInfantryAtTerritory(territory)) troops.append(x);
    for (CavalryPiece *x : p->getCavalryAtTerritory(territory)) troops.append(x);
    for (CatapultPiece *x : p->getCatapultsAtTerritory(territory)) troops.append(x);
    return troops;
}

int countType(const QList<GamePiece*> &pieces, GamePiece::Type type)
{
    return int(std::count_if(pieces.begin(), pieces.end(), [type](GamePiece *x) { return x->getType() == type; }));
}

void appendInt32(QByteArray *out, qint32 v)
{
    char buf[4];
    qToLittleEndian(v, buf);
    out->append(buf, 4);
}

} // namespace

HeadlessGame::HeadlessGame(MapGraph *graph, const QStringList &landTerritories, quint64 seed, int maxRounds)
    : m_graph(graph)
    , m_land(landTerritories)
    , m_rng(seed)
    , m_seed(seed)
    , m_maxRounds(maxRounds)
{
    for (int i = 0; i < m_land.size(); ++i) m_landIndex.insert(m_land[i], i);

    // Land-connected regions: flood fill over land neighbours, seas excluded.
    int region = 0;
    for (const QString &start : m_land) {
        if (m_region.contains(start)) continue;
        QList<QString> stack{start};
        while (!stack.isEmpty()) {
            const QString t = stack.takeLast();
            if (m_region.contains(t)) continue;
            m_region.insert(t, region);
            for (const QString &n : m_graph->getNeighbors(t)) {
                if (m_landIndex.contains(n) && !m_region.contains(n)) stack.append(n);
            }
        }
        ++region;
    }
}

QSet<int> HeadlessGame::regionsOf(const Player *p) const
{
    QSet<int> r;
    auto add = [&](const QString &t) { auto it = m_region.constFind(t); if (it != m_region.constEnd()) r.insert(*it); };
    for (const QString &t : p->getOwnedTerritories()) add(t);
    for (const CaesarPiece *x : p->getCaesars()) add(x->getTerritoryName());
    for (const GeneralPiece *x : p->getGenerals()) add(x->getTerritoryName());
    for (const InfantryPiece *x : p->getInfantry()) add(x->getTerritoryName());
    for (const CavalryPiece *x : p->getCavalry()) add(x->getTerritoryName());
    for (const CatapultPiece *x : p->getCatapults()) add(x->getTerritoryName());
    return r;
}

bool HeadlessGame::isSettled() const
{
    QSet<int> claimed;
    for (const Player *p : m_players) {
        if (p->getCaesarCount() == 0) continue;
        const QSet<int> mine = regionsOf(p);
        if (claimed.intersects(mine)) return false;
        claimed.unite(mine);
    }
    return true;
}

HeadlessGame::~HeadlessGame()
{
    qDeleteAll(m_players);  // each Player owns its pieces and cities as QObject children
}

GameResult HeadlessGame::play(int gameId, QByteArray *boardsOut)
{
    // The AI's Monte Carlo estimates use rand(), whose state is per-thread on MSVC.
    std::srand(unsigned(m_seed ^ (m_seed >> 32)));
    GamePiece::resetCounter();

    for (int i = 0; i < BoardFormat::kPlayers; ++i) {
        Player *p = new Player(QChar('A' + i), kHomeProvinces[i]);
        p->setIsAI(true);
        m_players.append(p);
    }

    int round = 1;
    int index = 0;
    while (true) {
        int alive = 0;
        for (Player *p : m_players) if (p->getCaesarCount() > 0) ++alive;
        if (alive <= 1 || isSettled()) {
            for (Player *p : m_players) if (p->getCaesarCount() > 0) m_result.winners += p->getId();
            m_result.settled = alive > 1;
            break;
        }
        if (round > m_maxRounds) {
            m_result.hitRoundLimit = true;
            break;
        }

        Player *p = m_players[index];
        m_round = round;
        if (p->getCaesarCount() > 0) {  // eliminated players have nothing left to do
            p->startTurn(true);
            recordBoard(gameId, round, index, boardsOut);
            ransomPhase(p);
            movementPhase(p);
            combatPhase(p);
            economyPhase(p);
            p->endTurn();
        }

        if (++index == m_players.size()) {
            index = 0;
            ++round;
        }
    }
    m_result.rounds = std::min(round, m_maxRounds);
    for (int i = 0; i < 10; ++i) m_result.attackOdds[i] = m_ai.attackStats().considered[i];
    m_result.attackTargetsAccepted = m_ai.attackStats().accepted;
    m_result.combinedAttacksPlanned = m_ai.attackStats().combinedAttacksPlanned;
    m_result.generalsCommitted = m_ai.attackStats().generalsCommitted;
    m_result.marchesPlanned = m_ai.attackStats().marchesPlanned;
    m_result.generalsMarching = m_ai.attackStats().generalsMarching;
    return m_result;
}

// ---------------------------------------------------------------------------
// Ransom (mirrors AIPlayer::executeReadingStatePhase): buy back generals before planning
// ---------------------------------------------------------------------------

void HeadlessGame::ransomPhase(Player *p)
{
    for (const RansomOffer &offer : m_ai.decideRansomOffers(p, m_players, m_inflation)) {
        if (!m_ai.acceptsRansom(offer.holder, p, offer.amount, m_inflation)) {
            ++m_result.ransomsRefused;
            continue;
        }
        AIDecisionMaker::executeRansom(p, offer.holder, offer.general, offer.amount);
        ++m_result.ransomsPaid;
        if (m_trace) *m_trace << "  RANSOM " << p->getId() << " paid " << offer.holder->getId() << " "
                              << offer.amount << " for G" << offer.general->getNumber() << "\n";
    }
}

// ---------------------------------------------------------------------------
// Movement (mirrors AIPlayer::executeMovementPhaseRiskBased, minus logging/galleys)
// ---------------------------------------------------------------------------

void HeadlessGame::movementPhase(Player *p)
{
    m_plan = m_ai.planMovement(p, m_players, m_graph);
    m_planCreated = true;
    for (const GeneralAssignment &a : m_plan.assignments) {
        if (hasEnemyPiecesAt(a.targetTerritory, p)) ++m_result.plannedAttacks;
    }
    auto leaderName = [](GamePiece *l) {
        return l->getType() == GamePiece::Type::Caesar ? QString("Caesar")
                                                        : QString("G%1").arg(static_cast<GeneralPiece*>(l)->getNumber());
    };
    auto enemyTroopsAt = [&](const QString &t) {
        int n = 0;
        for (Player *o : m_players) if (o != p) n += troopsAt(o, t).size();
        return n;
    };
    if (m_trace) {
        *m_trace << "\n=== round " << m_round << " player " << p->getId() << " | wallet " << p->getWallet()
                 << " | territories " << p->getOwnedTerritoryCount() << " | troops "
                 << p->getInfantryCount() + p->getCavalryCount() + p->getCatapultCount()
                 << " | generals " << p->getGenerals().size() << "\n";
        *m_trace << "  plan: " << m_plan.summary << "\n";
        for (const QString &note : m_ai.attackStageNotes()) *m_trace << "  [attack stage] " << note << "\n";
        for (const GeneralAssignment &a : m_plan.assignments) {
            if (!a.general) continue;
            *m_trace << "    " << leaderName(a.general) << " @" << a.general->getTerritoryName()
                     << " legion=" << legionOf(a.general).size() << " here=" << troopsAt(p, a.general->getTerritoryName()).size()
                     << " -> " << a.targetTerritory << " [" << a.missionType << "] take=" << a.troopsToTake
                     << " ids=" << a.troopIds.size()
                     << (hasEnemyPiecesAt(a.targetTerritory, p) ? QString(" ENEMY(%1 troops)").arg(enemyTroopsAt(a.targetTerritory)) : QString())
                     << (m_graph->areAdjacent(a.general->getTerritoryName(), a.targetTerritory) ? " adj" : " far")
                     << "\n";
        }
    }

    for (int iteration = 0; iteration < kMaxMoveIterations; ++iteration) {
        ScoredMove best = m_ai.getNextMoveFromPlan(m_plan, p, m_players, m_graph);

        if (!best.isValid()) {
            bool anyMovesLeft = false;
            for (GeneralPiece *g : p->getGenerals()) {
                if (g->getMovesRemaining() >= 1.0) { anyMovesLeft = true; break; }
            }
            if (anyMovesLeft) {
                m_plan = m_ai.planMovement(p, m_players, m_graph);
                best = m_ai.getNextMoveFromPlan(m_plan, p, m_players, m_graph);
            }
            if (!best.isValid()) { ++m_result.endNoMove; if (m_trace) *m_trace << "  end: plan exhausted\n"; return; }
        }
        if (best.score <= 0) { ++m_result.endNonPositive; return; }

        GamePiece *leader = best.leader;
        if (leader->getMovesRemaining() <= 0) {
            leader->setMovesRemaining(0);
            continue;
        }

        // Leaders cannot capture or fight without troops that can follow them.
        if (!p->ownsTerritory(best.destination) || hasEnemyPiecesAt(best.destination, p)) {
            bool troopsCanFollow = false;
            for (GamePiece *t : troopsAt(p, leader->getTerritoryName())) {
                if (t->getMovesRemaining() > 0) { troopsCanFollow = true; break; }
            }
            if (!troopsCanFollow) {
                ++m_result.dropNoTroopsFollow;
                if (m_trace) *m_trace << "  drop " << leaderName(leader) << " -> " << best.destination << ": no troops can follow\n";
                leader->setMovesRemaining(0);
                continue;
            }
        }

        // The plan may name a multi-hop target; fall back to the best one-step move.
        const QStringList valid = legalDestinations(p, leader);
        if (!valid.contains(best.destination)) {
            bool found = false;
            for (const ScoredMove &alt : m_ai.getAllScoredMoves(p, m_players, m_graph)) {
                if (alt.leader == leader && valid.contains(alt.destination)) {
                    best = alt;
                    found = true;
                    break;
                }
            }
            if (!found) {
                ++m_result.dropNotOneStep;
                leader->setMovesRemaining(0);
                continue;
            }
            ++m_result.fallbackUsed;
        }

        if (best.destination == leader->getTerritoryName()) {
            ++m_result.dropStay;
            leader->setMovesRemaining(0);
            continue;
        }

        // Caesar stays home unless the player is down to fewer than 2 generals and
        // has at least 5 troops ready to go with him.
        if (leader->getType() == GamePiece::Type::Caesar) {
            if (p->getGenerals().size() >= 2) {
                ++m_result.dropCaesarSafety;
                leader->setMovesRemaining(0);
                continue;
            }
            const QList<int> caesarLegion = legionOf(leader);
            QSet<int> assigned;
            for (GeneralPiece *g : p->getGenerals()) for (int id : g->getLegion()) assigned.insert(id);
            int available = 0;
            for (int id : caesarLegion) {
                GamePiece *t = p->getPieceByUniqueId(id);
                if (t && t->getMovesRemaining() > 0) ++available;
            }
            for (GamePiece *t : troopsAt(p, leader->getTerritoryName())) {
                if (t->getMovesRemaining() > 0 && !caesarLegion.contains(t->getUniqueId())
                    && !assigned.contains(t->getUniqueId())) {
                    ++available;
                }
            }
            if (available < 5) {
                ++m_result.dropCaesarSafety;
                leader->setMovesRemaining(0);
                continue;
            }
        }

        // A general heading home for more troops first hands its legion to a leader here.
        if (best.destination == p->getHomeProvinceName() && best.reason.contains("home", Qt::CaseInsensitive)
            && leader->getType() == GamePiece::Type::General
            && !static_cast<GeneralPiece*>(leader)->getLegion().isEmpty()) {
            transferTroopsToOtherGeneral(p, static_cast<GeneralPiece*>(leader));
        }

        const QString from = leader->getTerritoryName();
        const bool intoEnemy = hasEnemyPiecesAt(best.destination, p);
        const int enemyThere = enemyTroopsAt(best.destination);
        if (moveLeader(p, leader, best.destination)) {
            if (m_trace) *m_trace << "  MOVE " << leaderName(leader) << " " << from << " -> " << best.destination
                                  << " with " << legionOf(leader).size() << " troops"
                                  << (intoEnemy ? QString(" INTO ENEMY (%1 troops)").arg(enemyThere) : QString())
                                  << " score=" << best.score << " | " << best.reason << "\n";
            ++m_result.movesMade;
            if (hasEnemyPiecesAt(best.destination, p)) {
                ++m_result.attackMovesMade;
                leader->setMovesRemaining(0);
                for (int id : legionOf(leader)) {
                    if (GamePiece *t = p->getPieceByUniqueId(id)) t->setMovesRemaining(0);
                }
            }
        } else {
            ++m_result.dropMoveRejected;
            leader->setMovesRemaining(0);
        }
    }
    ++m_result.stalledTurns;
}

QStringList HeadlessGame::legalDestinations(Player *p, GamePiece *leader) const
{
    const QString here = leader->getTerritoryName();
    QStringList destinations = m_graph->getNeighbors(here);
    for (const QString &t : m_graph->getRoadConnectedTerritories(here, p)) {
        if (!destinations.contains(t)) destinations.append(t);
    }
    // No galleys in the headless game, so no leader may enter a sea.
    destinations.erase(std::remove_if(destinations.begin(), destinations.end(),
                                      [this](const QString &t) { return m_graph->isSeaTerritory(t); }),
                       destinations.end());
    return destinations;
}

bool HeadlessGame::moveLeader(Player *p, GamePiece *leader, const QString &dest)
{
    if (leader->getMovesRemaining() <= 0) return false;
    if (!legalDestinations(p, leader).contains(dest)) return false;

    const QString current = leader->getTerritoryName();
    const QList<GamePiece*> allTroops = troopsAt(p, current);
    const bool enemies = hasEnemyPiecesAt(dest, p);

    if (allTroops.isEmpty()) {
        // Alone, a leader may only walk through its own territory.
        if (enemies || !p->ownsTerritory(dest)) return false;
        setLastTerritoryOf(leader, current);
        leader->setTerritoryName(dest);
        leader->setMovesRemaining(leader->getMovesRemaining() - 1);
        return true;
    }

    // The troop dialog only offers troops that are here; keep at most a full legion.
    QSet<int> here;
    for (GamePiece *t : allTroops) here.insert(t->getUniqueId());
    QList<int> selected;
    for (int id : decideLegionComposition(p, leader, allTroops)) {
        if (here.contains(id) && !selected.contains(id) && selected.size() < kMaxLegion) selected.append(id);
    }

    if (selected.isEmpty() && (enemies || !p->ownsTerritory(dest))) return false;
    for (GamePiece *t : allTroops) {
        if (selected.contains(t->getUniqueId()) && t->getMovesRemaining() <= 0) return false;
    }

    setLegionOf(leader, selected);
    setLastTerritoryOf(leader, current);
    leader->setTerritoryName(dest);
    leader->setMovesRemaining(leader->getMovesRemaining() - 1);
    for (GamePiece *t : allTroops) {
        if (selected.contains(t->getUniqueId())) {
            t->setTerritoryName(dest);
            t->setMovesRemaining(t->getMovesRemaining() - 1);
        }
    }
    if (!enemies) conquer(dest, p);  // dest is never a sea here
    return true;
}

QList<int> HeadlessGame::decideLegionComposition(Player *p, GamePiece *leader, const QList<GamePiece*> &availableTroops)
{
    QList<int> selected;
    const bool isCaesar = leader->getType() == GamePiece::Type::Caesar;
    const int leaderNumber = isCaesar ? 0 : static_cast<GeneralPiece*>(leader)->getNumber();
    const QList<int> currentLegion = legionOf(leader);

    auto availableWithMoves = [&](int id) {
        for (GamePiece *t : availableTroops) {
            if (t->getUniqueId() == id) return t->getMovesRemaining() > 0;
        }
        return false;
    };

    int plannedTroops = 0;
    QList<int> plannedIds;
    bool hasAssignment = false;
    QString mission;
    if (m_planCreated && !m_plan.isEmpty()) {
        for (const GeneralAssignment &a : m_plan.assignments) {
            if (a.general == leader) {
                hasAssignment = true;
                plannedTroops = a.troopsToTake;
                plannedIds = a.troopIds;
                mission = a.missionType;
                break;
            }
        }
    }

    // A general that has arrived home switches to quota pickup.
    if (hasAssignment && mission == "ReturnHome" && leader->getTerritoryName() == p->getHomeProvinceName()) {
        hasAssignment = false;
    }

    if (hasAssignment && (mission == "ReturnHome" || mission == "Defend" || mission == "PickupTroops")) {
        for (int id : currentLegion) if (availableWithMoves(id)) selected.append(id);
        if (mission == "Defend" && !plannedIds.isEmpty()) {
            for (int id : plannedIds) {
                if (!selected.contains(id) && availableWithMoves(id)) selected.append(id);
            }
            if (selected.size() < plannedTroops) {
                for (GamePiece *t : availableTroops) {
                    if (selected.size() >= plannedTroops) break;
                    if (selected.contains(t->getUniqueId()) || t->getMovesRemaining() <= 0) continue;
                    selected.append(t->getUniqueId());
                }
            }
        }
        return selected;
    }

    // Attack missions march with exactly the troops the attack stage gave this general.
    if (hasAssignment && mission == "Attack") {
        for (int id : plannedIds) if (availableWithMoves(id)) selected.append(id);
        return selected;
    }

    if (hasAssignment && !plannedIds.isEmpty()) {
        for (int id : currentLegion) if (availableWithMoves(id)) selected.append(id);
        for (int id : plannedIds) {
            if (!selected.contains(id) && availableWithMoves(id)) selected.append(id);
        }
        if (selected.size() < plannedTroops
            && (mission == "Defend" || mission == "Attack" || mission == "ExpandWithTroops")) {
            for (GamePiece *t : availableTroops) {
                if (selected.size() >= plannedTroops) break;
                if (selected.contains(t->getUniqueId()) || t->getMovesRemaining() <= 0) continue;
                selected.append(t->getUniqueId());
            }
        }
        return selected;
    }

    if (hasAssignment && plannedTroops == 0 && mission != "ReturnHome" && mission != "Defend") {
        return selected;  // generals cannot capture without troops
    }

    // Quota fallback: spread troops across Caesar and the generals.
    const int minTroops = isCaesar ? 6 : 0;
    const int totalTroops = p->getInfantryCount() + p->getCavalryCount() + p->getCatapultCount();
    const int numLeaders = p->getGenerals().size() + 1;
    int quota = totalTroops / numLeaders;
    if (leaderNumber <= totalTroops % numLeaders) quota += 1;
    if (isCaesar && quota < minTroops) quota = minTroops;

    QSet<int> assigned;
    for (CaesarPiece *c : p->getCaesars()) {
        if (!isCaesar || c != leader) for (int id : c->getLegion()) assigned.insert(id);
    }
    for (GeneralPiece *g : p->getGenerals()) {
        if (isCaesar || g != leader) for (int id : g->getLegion()) assigned.insert(id);
    }

    QList<GamePiece*> inf, cav, cat;
    for (GamePiece *t : availableTroops) {
        const int id = t->getUniqueId();
        if (currentLegion.contains(id)) {
            if (t->getMovesRemaining() > 0) selected.append(id);
            continue;
        }
        if (assigned.contains(id) || t->getMovesRemaining() <= 0) continue;
        if (t->getType() == GamePiece::Type::Infantry) inf.append(t);
        else if (t->getType() == GamePiece::Type::Cavalry) cav.append(t);
        else if (t->getType() == GamePiece::Type::Catapult) cat.append(t);
    }

    int size = selected.size();
    int iInf = 0, iCav = 0, iCat = 0;
    while (size < kMaxLegion && size < quota) {
        bool added = false;
        if (iCat < cat.size() && size < kMaxLegion && size < quota) { selected.append(cat[iCat++]->getUniqueId()); ++size; added = true; }
        if (iCav < cav.size() && size < kMaxLegion && size < quota) { selected.append(cav[iCav++]->getUniqueId()); ++size; added = true; }
        if (iInf < inf.size() && size < kMaxLegion && size < quota) { selected.append(inf[iInf++]->getUniqueId()); ++size; added = true; }
        if (!added) break;
    }
    if (isCaesar) {
        while (size < minTroops && size < kMaxLegion) {
            if (iCat < cat.size()) selected.append(cat[iCat++]->getUniqueId());
            else if (iCav < cav.size()) selected.append(cav[iCav++]->getUniqueId());
            else if (iInf < inf.size()) selected.append(inf[iInf++]->getUniqueId());
            else break;
            ++size;
        }
    }
    return selected;
}

bool HeadlessGame::transferTroopsToOtherGeneral(Player *p, GeneralPiece *fromGeneral)
{
    const QString territory = fromGeneral->getTerritoryName();
    const QList<int> fromLegion = fromGeneral->getLegion();
    if (fromLegion.isEmpty()) return false;

    GeneralPiece *recipient = nullptr;
    int recipientSpace = 0;
    for (GeneralPiece *other : p->getGenerals()) {
        if (other == fromGeneral || other->getTerritoryName() != territory) continue;
        const int size = other->getLegion().size();
        const int space = kMaxLegion - size;
        if (space > 0 && size < fromLegion.size() && space > recipientSpace) {
            recipient = other;
            recipientSpace = space;
        }
    }

    // Caesar takes priority for troops whenever he is here and has room.
    for (CaesarPiece *caesar : p->getCaesars()) {
        if (caesar->getTerritoryName() != territory) continue;
        const int space = kMaxLegion - caesar->getLegion().size();
        if (space > 0) {
            QList<int> remaining = fromLegion;
            int moved = 0;
            for (int id : fromLegion) {
                if (moved >= space) break;
                remaining.removeOne(id);
                caesar->addToLegion(id);
                ++moved;
            }
            fromGeneral->setLegion(remaining);
            return moved > 0;
        }
    }

    if (!recipient) return false;
    QList<int> remaining = fromLegion;
    const int maxMoved = std::min(recipientSpace, int(fromLegion.size()));
    int moved = 0;
    for (int id : fromLegion) {
        if (moved >= maxMoved) break;
        remaining.removeOne(id);
        recipient->addToLegion(id);
        ++moved;
    }
    fromGeneral->setLegion(remaining);
    return moved > 0;
}

void HeadlessGame::conquer(const QString &territory, Player *newOwner)
{
    for (Player *prev : m_players) {
        if (prev == newOwner || !prev->ownsTerritory(territory)) continue;
        if (City *city = prev->getCityAtTerritory(territory)) {
            prev->removeCity(city);
            city->setOwner(newOwner->getId());
            city->setParent(newOwner);
            newOwner->addCity(city);
        }
        prev->unclaimTerritory(territory);
    }
    newOwner->claimTerritory(territory);
}

// ---------------------------------------------------------------------------
// Combat (mirrors PlayerInfoWidget::onEndTurnClicked + CombatDialog)
// ---------------------------------------------------------------------------

void HeadlessGame::combatPhase(Player *p)
{
    QSet<QString> fought;
    while (true) {
        // Land territories in QMap (alphabetical) order, as the AI always takes first().
        QStringList candidates;
        for (const QString &t : m_land) {
            if (fought.contains(t) || p->getPiecesAtTerritory(t).isEmpty()) continue;
            for (Player *other : m_players) {
                if (other != p && !other->getPiecesAtTerritory(t).isEmpty()) { candidates.append(t); break; }
            }
        }
        if (candidates.isEmpty()) return;
        std::sort(candidates.begin(), candidates.end());
        const QString territory = candidates.first();
        fought.insert(territory);

        // Only the first enemy in turn order with pieces here is fought this turn.
        Player *defender = nullptr;
        for (Player *other : m_players) {
            if (other != p && !other->getPiecesAtTerritory(territory).isEmpty()) { defender = other; break; }
        }
        resolveCombat(p, defender, territory);
    }
}

void HeadlessGame::resolveCombat(Player *attacker, Player *defender, const QString &territory)
{
    // Attackers fight only with troops in a leader's legion; defenders with every troop here.
    QList<GamePiece*> att;
    QList<GamePiece*> leaders;
    for (CaesarPiece *c : attacker->getCaesarsAtTerritory(territory)) leaders.append(c);
    for (GeneralPiece *g : attacker->getGeneralsAtTerritory(territory)) leaders.append(g);
    for (GamePiece *leader : leaders) {
        for (int id : legionOf(leader)) {
            GamePiece *t = attacker->getPieceByUniqueId(id);
            if (t && isTroop(t) && t->getTerritoryName() == territory && !att.contains(t)) att.append(t);
        }
    }
    QList<GamePiece*> def = troopsAt(defender, territory);

    if (att.isEmpty() && def.isEmpty()) return;  // leaders only: nobody can be hit
    ++m_result.combats;
    if (m_trace) *m_trace << "  COMBAT at " << territory << ": " << attacker->getId() << " " << att.size()
                          << " troops vs " << defender->getId() << " " << def.size() << " troops\n";
    if (def.isEmpty()) { attackerWins(attacker, defender, territory); return; }
    if (att.isEmpty()) { defenderWins(attacker, defender, territory); return; }

    City *defCity = defender->getCityAtTerritory(territory);
    const bool fortified = defCity && defCity->isFortified();
    std::uniform_int_distribution<int> die(1, 6);

    bool attackersTurn = true;
    bool firstShot = true;
    while (!att.isEmpty() && !def.isEmpty()) {
        if (attackersTurn && !firstShot) {
            // The AI attacker weighs retreat each time the turn comes back to it.
            ArmyComposition a, d;
            a.infantry = countType(att, GamePiece::Type::Infantry);
            a.cavalry = countType(att, GamePiece::Type::Cavalry);
            a.catapults = countType(att, GamePiece::Type::Catapult);
            a.generals = attacker->getGeneralsAtTerritory(territory).size();
            a.hasCaesar = !attacker->getCaesarsAtTerritory(territory).isEmpty();
            d.infantry = countType(def, GamePiece::Type::Infantry);
            d.cavalry = countType(def, GamePiece::Type::Cavalry);
            d.catapults = countType(def, GamePiece::Type::Catapult);
            d.generals = defender->getGeneralsAtTerritory(territory).size();
            d.hasCaesar = !defender->getCaesarsAtTerritory(territory).isEmpty();
            CombatTerrain terrain;
            terrain.territoryName = territory;
            terrain.defenderHasFortifiedCity = fortified;
            CombatSimulator sim;
            sim.initializeBattle(a, d, terrain);
            if (sim.calculateWinProbability(1000).attackerWinChance < kRetreatBelow) {
                ++m_result.retreats;
                retreat(attacker, territory);
                return;
            }
        }
        firstShot = false;

        QList<GamePiece*> &targets = attackersTurn ? def : att;
        QList<GamePiece*> catapults;
        for (GamePiece *t : targets) if (t->getType() == GamePiece::Type::Catapult) catapults.append(t);
        const QList<GamePiece*> &pool = catapults.isEmpty() ? targets : catapults;
        GamePiece *target = pool[std::uniform_int_distribution<int>(0, int(pool.size()) - 1)(m_rng)];

        const int attAdv = countType(att, GamePiece::Type::Catapult);
        const int defAdv = countType(def, GamePiece::Type::Catapult) + (fortified ? 1 : 0);
        const int net = attackersTurn ? std::max(attAdv - defAdv, 0) : std::max(defAdv - attAdv, 0);
        const int needed = target->getType() == GamePiece::Type::Infantry ? 4
                         : target->getType() == GamePiece::Type::Cavalry ? 5 : 6;
        if (die(m_rng) + net >= needed) {
            targets.removeOne(target);
            deleteTroop(attackersTurn ? defender : attacker, target);
        }
        attackersTurn = !attackersTurn;
    }

    if (def.isEmpty()) attackerWins(attacker, defender, territory);
    else defenderWins(attacker, defender, territory);
}

void HeadlessGame::retreat(Player *attacker, const QString &territory)
{
    QList<GamePiece*> leaders;
    for (CaesarPiece *c : attacker->getCaesarsAtTerritory(territory)) leaders.append(c);
    for (GeneralPiece *g : attacker->getGeneralsAtTerritory(territory)) leaders.append(g);
    for (GamePiece *leader : leaders) {
        const QString back = lastTerritoryOf(leader);
        if (back.isEmpty()) continue;
        for (int id : legionOf(leader)) {
            GamePiece *t = attacker->getPieceByUniqueId(id);
            if (t && t->getTerritoryName() == territory) t->setTerritoryName(back);
        }
        leader->setTerritoryName(back);
    }
    attacker->unclaimTerritory(territory);
}

void HeadlessGame::attackerWins(Player *attacker, Player *defender, const QString &territory)
{
    for (GamePiece *t : troopsAt(defender, territory)) deleteTroop(defender, t);
    if (!defender->getCaesarsAtTerritory(territory).isEmpty()) {
        caesarTakeover(attacker, defender);
        return;
    }
    captureGenerals(attacker, defender, territory);
    conquer(territory, attacker);
}

void HeadlessGame::defenderWins(Player *attacker, Player *defender, const QString &territory)
{
    for (GamePiece *t : troopsAt(attacker, territory)) deleteTroop(attacker, t);
    if (!attacker->getCaesarsAtTerritory(territory).isEmpty()) {
        caesarTakeover(defender, attacker);
    } else {
        captureGenerals(defender, attacker, territory);
    }
    attacker->unclaimTerritory(territory);
}

void HeadlessGame::caesarTakeover(Player *winner, Player *loser)
{
    ++m_result.caesarsKilled;
    for (CaesarPiece *c : QList<CaesarPiece*>(loser->getCaesars())) {
        loser->removeCaesar(c);
        delete c;
    }

    winner->addMoney(loser->getWallet() + 100);
    loser->setWallet(0);

    for (const QString &t : QStringList(loser->getOwnedTerritories())) {
        loser->unclaimTerritory(t);
        winner->claimTerritory(t);
    }
    for (City *city : QList<City*>(loser->getCities())) {
        loser->removeCity(city);
        city->setOwner(winner->getId());
        city->setParent(winner);
        winner->addCity(city);
    }
    for (GeneralPiece *g : QList<GeneralPiece*>(loser->getGenerals())) {
        loser->removeGeneral(g);
        g->setPlayer(winner->getId());
        g->setParent(winner);
        winner->addGeneral(g);
    }
    for (GeneralPiece *g : QList<GeneralPiece*>(loser->getCapturedGenerals())) {
        loser->removeCapturedGeneral(g);
        g->setParent(winner);
        if (g->getPlayer() == winner->getId()) {
            g->clearCaptured();
            winner->addGeneral(g);
        } else {
            g->setCapturedBy(winner->getId());
            winner->addCapturedGeneral(g);
        }
    }
    for (InfantryPiece *x : QList<InfantryPiece*>(loser->getInfantry())) {
        loser->removeInfantry(x); x->setPlayer(winner->getId()); x->setParent(winner); winner->addInfantry(x);
    }
    for (CavalryPiece *x : QList<CavalryPiece*>(loser->getCavalry())) {
        loser->removeCavalry(x); x->setPlayer(winner->getId()); x->setParent(winner); winner->addCavalry(x);
    }
    for (CatapultPiece *x : QList<CatapultPiece*>(loser->getCatapults())) {
        loser->removeCatapult(x); x->setPlayer(winner->getId()); x->setParent(winner); winner->addCatapult(x);
    }
}

void HeadlessGame::captureGenerals(Player *captor, Player *loser, const QString &territory)
{
    for (GeneralPiece *g : loser->getGeneralsAtTerritory(territory)) {
        loser->removeGeneral(g);
        g->setCapturedBy(captor->getId());
        g->setParent(captor);
        captor->addCapturedGeneral(g);
    }
}

void HeadlessGame::deleteTroop(Player *owner, GamePiece *troop)
{
    switch (troop->getType()) {
    case GamePiece::Type::Infantry: owner->removeInfantry(static_cast<InfantryPiece*>(troop)); break;
    case GamePiece::Type::Cavalry: owner->removeCavalry(static_cast<CavalryPiece*>(troop)); break;
    case GamePiece::Type::Catapult: owner->removeCatapult(static_cast<CatapultPiece*>(troop)); break;
    default: return;
    }
    delete troop;
}

// ---------------------------------------------------------------------------
// Economy (mirrors PlayerInfoWidget::onEndTurnClicked + PurchaseDialog)
// ---------------------------------------------------------------------------

void HeadlessGame::economyPhase(Player *p)
{
    p->addMoney(income(p));

    int highestIncome = 0;
    for (Player *x : m_players) highestIncome = std::max(highestIncome, income(x));
    if (highestIncome >= 200 && m_inflation < 3) m_inflation = 3;
    else if (highestIncome >= 100 && m_inflation < 2) m_inflation = 2;

    QStringList cityOptions, fortificationOptions;
    for (const QString &t : p->getOwnedTerritories()) {
        if (!p->getCityAtTerritory(t) && m_graph->isLandTerritory(t)) cityOptions.append(t);
    }
    for (City *c : p->getCities()) {
        if (!c->isFortified()) fortificationOptions.append(c->getTerritoryName());
    }

    // No sea zones offered, so the AI never buys galleys.
    const AIPurchaseDecision d = m_ai.decidePurchases(p, m_players, m_graph, p->getWallet(), m_inflation,
                                                      cityOptions, fortificationOptions, QStringList(),
                                                      p->getGalleyCount());

    // Troops are placed at home, so they need a home city that is not being destroyed.
    const QString home = p->getHomeProvinceName();
    const bool canBuyTroops = p->getCityAtTerritory(home) && !d.citiesToDestroy.contains(home);
    int infantryLeft = kInfantrySupply, cavalryLeft = kCavalrySupply, catapultsLeft = kCatapultSupply;
    for (Player *x : m_players) {
        infantryLeft -= x->getInfantryCount();
        cavalryLeft -= x->getCavalryCount();
        catapultsLeft -= x->getCatapultCount();
    }
    const int nInf = canBuyTroops ? std::clamp(d.infantry, 0, std::max(infantryLeft, 0)) : 0;
    const int nCav = canBuyTroops ? std::clamp(d.cavalry, 0, std::max(cavalryLeft, 0)) : 0;
    const int nCat = canBuyTroops ? std::clamp(d.catapults, 0, std::max(catapultsLeft, 0)) : 0;

    QMap<QString, bool> cities;
    for (auto it = d.cities.begin(); it != d.cities.end(); ++it) {
        if (cityOptions.contains(it.key())) cities.insert(it.key(), it.value());
    }
    QStringList fortifications;
    for (const QString &t : d.fortifications) {
        if (fortificationOptions.contains(t) && !fortifications.contains(t)) fortifications.append(t);
    }

    int cost = nInf * kInfantryCost + nCav * kCavalryCost + nCat * kCatapultCost
             + fortifications.size() * kFortificationCost;
    for (bool fortified : cities) cost += fortified ? kCityCost + kFortificationCost : kCityCost;
    cost *= m_inflation;

    if (cost > p->getWallet()) {
        ++m_result.unaffordablePurchases;
        return;
    }
    p->spendMoney(cost);

    for (auto it = cities.begin(); it != cities.end(); ++it) {
        p->addCity(new City(p->getId(), Position{-1, -1}, it.key(), it.value(), p));
    }
    for (const QString &t : fortifications) {
        if (City *c = p->getCityAtTerritory(t)) c->addFortification();
    }
    for (int i = 0; i < nInf; ++i) p->addInfantry(new InfantryPiece(p->getId(), home, p));
    for (int i = 0; i < nCav; ++i) p->addCavalry(new CavalryPiece(p->getId(), home, p));
    for (int i = 0; i < nCat; ++i) p->addCatapult(new CatapultPiece(p->getId(), home, p));
    for (const QString &t : d.citiesToDestroy) {
        if (City *c = p->getCityAtTerritory(t)) {
            p->removeCity(c);
            delete c;
        }
    }
}

bool HeadlessGame::hasEnemyPiecesAt(const QString &territory, const Player *p) const
{
    for (Player *other : m_players) {
        if (other != p && !other->getPiecesAtTerritory(territory).isEmpty()) return true;
    }
    return false;
}

Player *HeadlessGame::ownerOf(const QString &territory) const
{
    for (Player *p : m_players) if (p->ownsTerritory(territory)) return p;
    return nullptr;
}

int HeadlessGame::income(const Player *p) const
{
    int total = 0;
    for (const QString &t : p->getOwnedTerritories()) total += m_graph->getValue(t);
    return total + 5 * int(p->getCities().size());
}

// ---------------------------------------------------------------------------
// Board record
// ---------------------------------------------------------------------------

void HeadlessGame::recordBoard(int gameId, int round, int playerIndex, QByteArray *out)
{
    using namespace BoardFormat;
    const int n = m_land.size();

    appendInt32(out, gameId);
    appendInt32(out, round);
    appendInt32(out, playerIndex);
    for (int c = 0; c < kPlayers; ++c) appendInt32(out, m_players[(playerIndex + c) % kPlayers]->getWallet());
    appendInt32(out, m_inflation);

    QByteArray matrix(n * kRows * kPlayers, 0);
    QByteArray city(n, 0);
    auto bump = [&](int territory, int row, int column) {
        char &cell = matrix[(territory * kRows + row) * kPlayers + column];
        if (quint8(cell) < 255) cell = char(quint8(cell) + 1);
    };

    for (int c = 0; c < kPlayers; ++c) {
        const Player *p = m_players[(playerIndex + c) % kPlayers];
        for (const QString &t : p->getOwnedTerritories()) {
            const int i = m_landIndex.value(t, -1);
            if (i >= 0) matrix[(i * kRows + 0) * kPlayers + c] = 1;
        }
        auto add = [&](const auto &pieces, int row) {
            for (const auto *piece : pieces) {
                const int i = m_landIndex.value(piece->getTerritoryName(), -1);
                if (i >= 0) bump(i, row, c);
            }
        };
        add(p->getCaesars(), 1);
        add(p->getGenerals(), 2);
        add(p->getInfantry(), 3);
        add(p->getCavalry(), 4);
        add(p->getCatapults(), 5);
        for (const City *ct : p->getCities()) {
            const int i = m_landIndex.value(ct->getTerritoryName(), -1);
            if (i >= 0) city[i] = ct->isFortified() ? 2 : 1;
        }
    }
    out->append(matrix);
    out->append(city);
    ++m_result.boards;
}
