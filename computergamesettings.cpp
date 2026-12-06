// Settings for a game played against a UCI engine or the built-in engine.

#include "computergamesettings.h"

#include <algorithm>

namespace {

QString pgnValue(QString value) {
    value = value.trimmed();
    if (value.isEmpty()) {
        value = QStringLiteral("?");
    }
    value.replace(QChar('\\'), QStringLiteral("\\\\"));
    value.replace(QChar('"'), QStringLiteral("\\\""));
    return value;
}

} // namespace

QString ComputerGameSettings::builtinDifficultyKey(BuiltinDifficulty difficulty) {
    switch (difficulty) {
    case BuiltinDifficulty::Beginner:
        return QStringLiteral("beginner");
    case BuiltinDifficulty::Intermediate:
        return QStringLiteral("intermediate");
    case BuiltinDifficulty::Club:
        return QStringLiteral("club");
    case BuiltinDifficulty::Strong:
        return QStringLiteral("strong");
    }
    return QStringLiteral("club");
}

ComputerGameSettings::BuiltinDifficulty
ComputerGameSettings::builtinDifficultyFromKey(const QString &key) {
    const QString normalized = key.trimmed().toLower();
    if (normalized == QStringLiteral("beginner")) {
        return BuiltinDifficulty::Beginner;
    }
    if (normalized == QStringLiteral("intermediate")) {
        return BuiltinDifficulty::Intermediate;
    }
    if (normalized == QStringLiteral("strong")) {
        return BuiltinDifficulty::Strong;
    }
    return BuiltinDifficulty::Club;
}

QString ComputerGameSettings::builtinEngineDisplayName(BuiltinDifficulty difficulty) {
    switch (difficulty) {
    case BuiltinDifficulty::Beginner:
        return QStringLiteral("ChessGui (Beginner)");
    case BuiltinDifficulty::Intermediate:
        return QStringLiteral("ChessGui (Intermediate)");
    case BuiltinDifficulty::Club:
        return QStringLiteral("ChessGui (Club)");
    case BuiltinDifficulty::Strong:
        return QStringLiteral("ChessGui (Strong)");
    }
    return QStringLiteral("ChessGui");
}

QString ComputerGameSettings::pgnTimeControl() const {
    const qint64 baseSeconds = std::max<qint64>(0, timeLimitMilliseconds) / 1000;
    const qint64 incrementSeconds = std::max<qint64>(0, incrementMilliseconds) / 1000;
    return QStringLiteral("%1+%2").arg(baseSeconds).arg(incrementSeconds);
}

QStringList ComputerGameSettings::pgnHeaders(const QString &result) const {
    return {
        QStringLiteral("[Event \"%1\"]").arg(pgnValue(event)),
        QStringLiteral("[Site \"%1\"]").arg(pgnValue(site)),
        QStringLiteral("[Date \"%1\"]").arg(pgnValue(date)),
        QStringLiteral("[Round \"%1\"]").arg(pgnValue(round)),
        QStringLiteral("[White \"%1\"]").arg(
            pgnValue(enginePlaysWhite ? engineName : playerName)),
        QStringLiteral("[Black \"%1\"]").arg(
            pgnValue(enginePlaysWhite ? playerName : engineName)),
        QStringLiteral("[TimeControl \"%1\"]").arg(pgnValue(pgnTimeControl())),
        QStringLiteral("[Result \"%1\"]").arg(pgnValue(result))
    };
}
