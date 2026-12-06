// Settings for a game played against a UCI engine or the built-in engine.

#ifndef CHESSGUI_COMPUTERGAMESETTINGS_H
#define CHESSGUI_COMPUTERGAMESETTINGS_H

#include <QMetaType>
#include <QString>
#include <QStringList>

#include <QtGlobal>

struct ComputerGameSettings {
    enum class BuiltinDifficulty {
        Beginner = 0,
        Intermediate = 1,
        Club = 2,
        Strong = 3
    };

    QString event = QStringLiteral("Casual Game");
    QString site = QStringLiteral("ChessGui");
    QString date;
    QString round = QStringLiteral("1");
    QString playerName = QStringLiteral("Player");
    QString engineName;
    bool enginePlaysWhite = false;
    bool useBuiltinEngine = false;
    BuiltinDifficulty builtinDifficulty = BuiltinDifficulty::Club;
    qint64 timeLimitMilliseconds = 300000;
    // Fischer increment granted to a player after each move played.
    qint64 incrementMilliseconds = 0;

    // Stable configuration key ("beginner", "intermediate", "club", "strong").
    [[nodiscard]] static QString builtinDifficultyKey(BuiltinDifficulty difficulty);
    [[nodiscard]] static BuiltinDifficulty builtinDifficultyFromKey(const QString &key);
    // Default PGN player name for the built-in opponent at the given level.
    [[nodiscard]] static QString builtinEngineDisplayName(BuiltinDifficulty difficulty);

    // PGN TimeControl tag derived from the numeric fields, e.g. "300+3".
    [[nodiscard]] QString pgnTimeControl() const;

    [[nodiscard]] QStringList pgnHeaders(const QString &result = QStringLiteral("*")) const;
};

Q_DECLARE_METATYPE(ComputerGameSettings::BuiltinDifficulty)

#endif // CHESSGUI_COMPUTERGAMESETTINGS_H
