// BoardGen: plays 6-player AI-vs-AI games with no UI and writes one board snapshot per
// player-turn, split by game into train.bin and val.bin (layout: headlessgame.h and meta.json).
//
//   BoardGen --games 1000 --val-fraction 0.1 --threads 8 --out board_data --seed 1

#include "headlessgame.h"
#include "mapgraph.h"

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTextStream>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

namespace {

quint64 splitmix64(quint64 x)
{
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

// Whole games go to one split, so near-identical consecutive boards never straddle it.
bool isValidationGame(quint64 baseSeed, int game, double valFraction)
{
    return double(splitmix64(baseSeed ^ (0xA5A5A5A5ull + quint64(game))) % 1000000) < valFraction * 1000000.0;
}

QStringList landTerritoriesById(const MapGraph &graph)
{
    QStringList land;
    for (const QString &name : graph.getTerritoryNames()) {
        if (graph.isLandTerritory(name)) land.append(name);
    }
    std::sort(land.begin(), land.end(), [&](const QString &a, const QString &b) {
        return graph.getTerritory(a).id < graph.getTerritory(b).id;
    });
    return land;
}

QString hms(double seconds)
{
    const qint64 s = qint64(seconds + 0.5);
    return QString("%1:%2:%3").arg(s / 3600, 2, 10, QChar('0')).arg((s / 60) % 60, 2, 10, QChar('0'))
                              .arg(s % 60, 2, 10, QChar('0'));
}

QString thousands(qint64 n)
{
    QString s = QString::number(n);
    for (int i = s.size() - 3; i > 0; i -= 3) s.insert(i, ',');
    return s;
}

} // namespace

int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName("BoardGen");

    QCommandLineParser parser;
    parser.setApplicationDescription("Headless 6-player AI games that write board snapshots for training.");
    parser.addHelpOption();
    QCommandLineOption gamesOpt("games", "Number of games to play.", "N", "100");
    QCommandLineOption valOpt("val-fraction", "Fraction of games written to val.bin.", "F", "0.1");
    QCommandLineOption threadsOpt("threads", "Games run in parallel (0 = all cores).", "N", "0");
    QCommandLineOption outOpt("out", "Output folder.", "DIR", "board_data");
    QCommandLineOption seedOpt("seed", "Base random seed; the same seed replays the same games.", "S", "1");
    QCommandLineOption roundsOpt("max-rounds", "Round limit per game (one round = every player's turn).", "R", "150");
    QCommandLineOption traceOpt("trace", "Write a readable log of game 0's plans and moves to FILE.", "FILE");
    parser.addOptions({gamesOpt, valOpt, threadsOpt, outOpt, seedOpt, roundsOpt, traceOpt});
    parser.process(app);

    const int games = std::max(1, parser.value(gamesOpt).toInt());
    const double valFraction = std::clamp(parser.value(valOpt).toDouble(), 0.0, 1.0);
    int threads = parser.value(threadsOpt).toInt();
    if (threads <= 0) threads = int(std::max(1u, std::thread::hardware_concurrency()));
    threads = std::min(threads, games);
    const quint64 seed = parser.value(seedOpt).toULongLong();
    const int maxRounds = std::max(1, parser.value(roundsOpt).toInt());
    const QString outDir = QDir(parser.value(outOpt)).absolutePath();

    MapGraph probe;
    const QStringList land = landTerritoriesById(probe);
    if (land.isEmpty()) {
        fprintf(stderr, "Could not load the map graph (images/territories.csv).\n");
        return 1;
    }
    const int recordBytes = BoardFormat::recordBytes(land.size());

    if (!QDir().mkpath(outDir)) {
        fprintf(stderr, "Cannot create output folder %s\n", qPrintable(outDir));
        return 1;
    }
    QFile trainFile(outDir + "/train.bin"), valFile(outDir + "/val.bin"), gamesFile(outDir + "/games.csv");
    if (!trainFile.open(QIODevice::WriteOnly) || !valFile.open(QIODevice::WriteOnly)
        || !gamesFile.open(QIODevice::WriteOnly | QIODevice::Text)) {
        fprintf(stderr, "Cannot write to %s\n", qPrintable(outDir));
        return 1;
    }
    QTextStream gamesCsv(&gamesFile);
    gamesCsv << "game,split,rounds,winners,settled,hit_round_limit,boards,combats,retreats,caesars_killed,"
                "unaffordable_purchases,stalled_turns,planned_attacks,moves_made,attack_moves_made,drop_no_troops_follow,"
                "drop_not_one_step,fallback_used,drop_stay,drop_caesar_safety,drop_move_rejected,end_no_move,"
                "end_non_positive,ransoms_paid,ransoms_refused,combined_attacks_planned,generals_committed,marches_planned,generals_marching,"
                "attack_targets_accepted,"
                "odds_0_10,odds_10_20,odds_20_30,odds_30_40,odds_40_50,odds_50_60,odds_60_70,odds_70_80,"
                "odds_80_90,odds_90_100\n";

    {
        QJsonObject meta;
        meta["format_version"] = BoardFormat::kVersion;
        meta["created"] = QDateTime::currentDateTime().toString(Qt::ISODate);
        meta["games"] = games;
        meta["val_fraction"] = valFraction;
        meta["seed"] = QString::number(seed);
        meta["max_rounds"] = maxRounds;
        meta["record_bytes"] = recordBytes;
        meta["endianness"] = "little";
        meta["header_int32"] = QJsonArray{"game", "round", "current_player",
                                          "wallet_c0", "wallet_c1", "wallet_c2", "wallet_c3", "wallet_c4", "wallet_c5",
                                          "inflation"};
        meta["matrix_uint8_shape"] = QJsonArray{land.size(), BoardFormat::kRows, BoardFormat::kPlayers};
        meta["matrix_rows"] = QJsonArray{"flag", "caesar", "generals", "infantry", "cavalry", "catapults"};
        meta["columns"] = "players in turn order; column 0 is current_player (0..5 = A..F)";
        meta["city_uint8_shape"] = QJsonArray{land.size()};
        meta["city_values"] = "0 none, 1 city, 2 fortified";
        meta["players"] = QJsonArray{"A", "B", "C", "D", "E", "F"};
        meta["home_provinces"] = QJsonArray{"Macedonia", "Galatia", "Egyptus", "Numidia", "Hispania", "Italia"};
        QJsonArray territories;
        for (const QString &t : land) {
            const Territory info = probe.getTerritory(t);
            QJsonArray neighbors;
            for (const QString &n : probe.getNeighbors(t)) neighbors.append(n);
            territories.append(QJsonObject{{"name", t}, {"id", info.id}, {"value", info.value},
                                           {"neighbors", neighbors}});
        }
        meta["land_territories"] = territories;
        QJsonArray seas;
        for (const QString &t : probe.getTerritoryNames()) {
            if (!probe.isSeaTerritory(t)) continue;
            QJsonArray neighbors;
            for (const QString &n : probe.getNeighbors(t)) neighbors.append(n);
            seas.append(QJsonObject{{"name", t}, {"id", probe.getTerritory(t).id}, {"neighbors", neighbors}});
        }
        meta["sea_territories"] = seas;
        QFile metaFile(outDir + "/meta.json");
        if (metaFile.open(QIODevice::WriteOnly)) metaFile.write(QJsonDocument(meta).toJson());
    }

    std::atomic<int> nextGame{0}, gamesDone{0};
    std::atomic<qint64> trainBoards{0}, valBoards{0}, roundsTotal{0}, winsTotal{0}, settledTotal{0};
    std::mutex writeMutex;

    auto worker = [&]() {
        MapGraph graph;  // one per thread: nothing in the game code is shared
        while (true) {
            const int game = nextGame.fetch_add(1);
            if (game >= games) return;
            const bool val = isValidationGame(seed, game, valFraction);
            QByteArray boards;
            HeadlessGame g(&graph, land, splitmix64(seed + quint64(game)), maxRounds);
            QFile traceFile;
            QTextStream traceStream;
            if (game == 0 && parser.isSet(traceOpt)) {
                traceFile.setFileName(parser.value(traceOpt));
                if (traceFile.open(QIODevice::WriteOnly | QIODevice::Text)) {
                    traceStream.setDevice(&traceFile);
                    g.setTrace(&traceStream);
                }
            }
            const GameResult r = g.play(game, &boards);
            traceStream.flush();

            std::lock_guard<std::mutex> lock(writeMutex);
            (val ? valFile : trainFile).write(boards);
            gamesCsv << game << ',' << (val ? "val" : "train") << ',' << r.rounds << ','
                     << r.winners << ',' << int(r.settled) << ',' << int(r.hitRoundLimit) << ','
                     << r.boards << ',' << r.combats << ',' << r.retreats << ',' << r.caesarsKilled << ','
                     << r.unaffordablePurchases << ',' << r.stalledTurns << ',' << r.plannedAttacks << ','
                     << r.movesMade << ',' << r.attackMovesMade << ',' << r.dropNoTroopsFollow << ','
                     << r.dropNotOneStep << ',' << r.fallbackUsed << ',' << r.dropStay << ','
                     << r.dropCaesarSafety << ',' << r.dropMoveRejected << ',' << r.endNoMove << ','
                     << r.endNonPositive << ',' << r.ransomsPaid << ',' << r.ransomsRefused << ','
                     << r.combinedAttacksPlanned << ',' << r.generalsCommitted << ',' << r.marchesPlanned << ','
                     << r.generalsMarching << ',' << r.attackTargetsAccepted;
            for (int i = 0; i < 10; ++i) gamesCsv << ',' << r.attackOdds[i];
            gamesCsv << '\n';
            (val ? valBoards : trainBoards) += r.boards;
            roundsTotal += r.rounds;
            if (r.settled) ++settledTotal;
            else if (!r.winners.isEmpty()) ++winsTotal;
            ++gamesDone;
        }
    };

    printf("[board-gen] %d games, %d threads, seed %llu, max %d rounds -> %s\n",
           games, threads, (unsigned long long)seed, maxRounds, qPrintable(outDir));
    fflush(stdout);

    const auto start = std::chrono::steady_clock::now();
    std::vector<std::thread> pool;
    for (int i = 0; i < threads; ++i) pool.emplace_back(worker);

    auto statusLine = [&]() {
        const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        const int done = gamesDone.load();
        const qint64 tr = trainBoards.load(), va = valBoards.load();
        const double rate = elapsed > 0 ? double(tr + va) / elapsed : 0.0;
        const QString eta = done > 0 ? hms(elapsed * double(games - done) / double(done)) : QString("--:--:--");
        const QString avg = done > 0 ? QString::number(double(roundsTotal.load()) / done, 'f', 0) : QString("-");
        return QString("[board-gen] games %1/%2 | boards %3 (train %4 / val %5) | %6 boards/s | avg %7 rounds/game"
                       " | elapsed %8 | ETA %9")
            .arg(done).arg(games).arg(thousands(tr + va)).arg(thousands(tr)).arg(thousands(va))
            .arg(rate, 0, 'f', 0).arg(avg).arg(hms(elapsed)).arg(eta);
    };

    int lastWidth = 0;
    while (gamesDone.load() < games) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        const QString line = statusLine();
        printf("\r%-*s", lastWidth, qPrintable(line));
        lastWidth = int(line.size());
        fflush(stdout);
    }
    for (std::thread &t : pool) t.join();

    trainFile.close();
    valFile.close();
    gamesCsv.flush();
    gamesFile.close();

    const QString line = statusLine();
    printf("\r%-*s\n\n", lastWidth, qPrintable(line));
    printf("Done.\n");
    printf("  train: %s boards -> %s\n", qPrintable(thousands(trainBoards.load())), qPrintable(outDir + "/train.bin"));
    printf("  val:   %s boards -> %s\n", qPrintable(thousands(valBoards.load())), qPrintable(outDir + "/val.bin"));
    printf("  games: %d won outright, %d settled (one survivor per land region), %d hit the %d-round limit"
           " (details in games.csv)\n",
           int(winsTotal.load()), int(settledTotal.load()),
           games - int(winsTotal.load()) - int(settledTotal.load()), maxRounds);
    printf("  layout: meta.json (%d land territories, %d bytes per board)\n", int(land.size()), recordBytes);
    return 0;
}
