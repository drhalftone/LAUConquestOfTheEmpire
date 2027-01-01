#ifndef HEADLESSGAME_H
#define HEADLESSGAME_H

#include <QByteArray>
#include <QHash>
#include <QList>
#include <QString>
#include <QStringList>
#include <random>

#include "aidecisionmaker.h"

class QTextStream;
class Player;
class MapGraph;
class GamePiece;
class GeneralPiece;

/**
 * @brief Layout of one board record in the generator's .bin files.
 *
 * Little-endian, fixed size, no padding:
 *   int32 gameId, int32 round, int32 currentPlayer (0..5 = A..F, the player in column 0)
 *   int32 wallet[6]           in column order
 *   int32 inflationMultiplier (1..3)
 *   uint8 matrix[numLand][6 rows][6 columns]
 *         rows: flag, caesar, generals, infantry, cavalry, catapults (counts clamped to 255)
 *         columns: players in turn order starting with the current player
 *   uint8 city[numLand]       0 none, 1 city, 2 fortified (always the flag's owner's city)
 * Land territories appear in the order listed in meta.json.
 */
namespace BoardFormat {
constexpr int kVersion = 1;
constexpr int kPlayers = 6;
constexpr int kRows = 6;
constexpr int kHeaderInts = 3 + kPlayers + 1;
inline int recordBytes(int numLand) { return 4 * kHeaderInts + numLand * kRows * kPlayers + numLand; }
}

struct GameResult {
    int rounds = 0;
    QString winners;           // surviving player ids, e.g. "BF"; empty if the round limit was hit
    bool settled = false;      // ended because no two survivors share a land region
    bool hitRoundLimit = false;
    int boards = 0;
    int combats = 0;
    int retreats = 0;
    int caesarsKilled = 0;
    int unaffordablePurchases = 0;  // AI asked for more than it could pay; purchase skipped
    int stalledTurns = 0;           // movement loop hit its safety cap
    int ransomsPaid = 0;
    int ransomsRefused = 0;
    int attackOdds[10] = {};        // planner's attack targets by win chance, 10% buckets
    int attackTargetsAccepted = 0;
    int combinedAttacksPlanned = 0;
    int generalsCommitted = 0;
    int marchesPlanned = 0;
    int generalsMarching = 0;

    // Movement diagnostics
    int plannedAttacks = 0;         // plan assignments aimed at a territory holding enemy pieces
    int movesMade = 0;
    int attackMovesMade = 0;        // successful moves into enemy pieces
    int dropNoTroopsFollow = 0;     // leader would enter enemy/unowned land with no troops able to follow
    int dropNotOneStep = 0;         // planned destination not adjacent, and no one-step fallback
    int fallbackUsed = 0;           // planned destination not adjacent, used a one-step fallback
    int dropStay = 0;
    int dropCaesarSafety = 0;
    int dropMoveRejected = 0;       // moveLeader refused (no troops selected, etc.)
    int endNoMove = 0;              // turn ended: plan had nothing left
    int endNonPositive = 0;         // turn ended: best move scored <= 0
};

/**
 * @brief One 6-player AI-vs-AI game with no UI, played as fast as possible.
 *
 * Reuses Player/GamePiece/City/MapGraph and the AI's AIDecisionMaker unchanged, and
 * re-implements the rules that live in the UI classes (PlayerInfoWidget, CombatDialog,
 * PurchaseDialog) and the AI's turn driver (AIPlayer::executeMovementPhaseRiskBased).
 * Galleys are never bought. Not thread-safe; use one instance per thread.
 */
class HeadlessGame
{
public:
    HeadlessGame(MapGraph *graph, const QStringList &landTerritories, quint64 seed, int maxRounds);
    ~HeadlessGame();

    // Plays the game to the end, appending one record per player-turn to boardsOut.
    GameResult play(int gameId, QByteArray *boardsOut);

    // Optional human-readable log of every turn's plan and moves (for debugging the AI).
    void setTrace(QTextStream *trace) { m_trace = trace; }

private:
    // Turn phases
    void ransomPhase(Player *p);
    void movementPhase(Player *p);
    void combatPhase(Player *p);
    void economyPhase(Player *p);

    // Movement
    bool moveLeader(Player *p, GamePiece *leader, const QString &dest);
    QStringList legalDestinations(Player *p, GamePiece *leader) const;
    QList<int> decideLegionComposition(Player *p, GamePiece *leader, const QList<GamePiece*> &availableTroops);
    bool transferTroopsToOtherGeneral(Player *p, GeneralPiece *fromGeneral);
    void conquer(const QString &territory, Player *newOwner);

    // Combat
    void resolveCombat(Player *attacker, Player *defender, const QString &territory);
    void retreat(Player *attacker, const QString &territory);
    void attackerWins(Player *attacker, Player *defender, const QString &territory);
    void defenderWins(Player *attacker, Player *defender, const QString &territory);
    void caesarTakeover(Player *winner, Player *loser);
    void captureGenerals(Player *captor, Player *loser, const QString &territory);
    void deleteTroop(Player *owner, GamePiece *troop);

    // Queries
    bool hasEnemyPiecesAt(const QString &territory, const Player *p) const;
    Player *ownerOf(const QString &territory) const;
    int income(const Player *p) const;

    void recordBoard(int gameId, int round, int playerIndex, QByteArray *out);

    // End of game: true when no two surviving players have pieces or territory in the same
    // land region, so no land move can ever bring them into contact again (without galleys
    // the map splits into Europe, Asia/Africa and seven islands).
    bool isSettled() const;
    QSet<int> regionsOf(const Player *p) const;

    MapGraph *m_graph;
    QStringList m_land;
    QHash<QString, int> m_landIndex;
    QHash<QString, int> m_region;  // land territory -> land-connected region id
    QList<Player*> m_players;
    std::mt19937_64 m_rng;
    quint64 m_seed;
    int m_maxRounds;
    int m_inflation = 1;

    AIDecisionMaker m_ai;
    MovementPlan m_plan;
    bool m_planCreated = false;
    GameResult m_result;
    QTextStream *m_trace = nullptr;
    int m_round = 0;
};

#endif // HEADLESSGAME_H
