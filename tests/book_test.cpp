// Unit tests for the opening book.

#include <QSet>
#include <QTest>

#include <algorithm>

#include "book.h"

class BookTest : public QObject {
    Q_OBJECT

private slots:
    void loadsBundledBook();
    void findsInitialOpeningMoves();
    void followsOpeningPosition();
    void picksWeightedOpeningMoves();
    void handlesMissingBook();
};

void BookTest::loadsBundledBook() {
    const Book book;
    QVERIFY(book.isLoaded());
    QVERIFY(book.errorString().isEmpty());
}

void BookTest::findsInitialOpeningMoves() {
    const Book book;
    const Rules position;
    const QList<Book::Entry> moves = book.moves(position);

    QVERIFY(moves.size() >= 5);
    QVERIFY(std::any_of(moves.cbegin(), moves.cend(), [](const Book::Entry &entry) {
        return Rules::toUci(entry.move) == QStringLiteral("e2e4");
    }));
    const auto selected = book.pickMove(position);
    QVERIFY(selected.has_value());
    QCOMPARE(Rules::toUci(*selected), QStringLiteral("e2e4"));
}

void BookTest::followsOpeningPosition() {
    const Book book;
    Rules position;
    QVERIFY(position.tryMove({6, 4}, {4, 4}));

    const QList<Book::Entry> moves = book.moves(position);
    QVERIFY(std::any_of(moves.cbegin(), moves.cend(), [](const Book::Entry &entry) {
        return Rules::toUci(entry.move) == QStringLiteral("e7e5");
    }));
}

void BookTest::picksWeightedOpeningMoves() {
    const Book book;
    const Rules position;
    const QList<Book::Entry> entries = book.moves(position);
    QVERIFY(entries.size() >= 2);

    // Same seed must reproduce the exact same move.
    const auto a = book.pickWeightedMove(position, 12345ULL);
    const auto b = book.pickWeightedMove(position, 12345ULL);
    QVERIFY(a.has_value());
    QVERIFY(b.has_value());
    QCOMPARE(Rules::toUci(*a), Rules::toUci(*b));

    // Across many seeds, weighted selection stays legal and introduces variety.
    QSet<QString> seen;
    for (std::uint64_t seed = 1; seed <= 64; ++seed) {
        const auto pick = book.pickWeightedMove(position, seed);
        QVERIFY(pick.has_value());
        QVERIFY(position.isValidMove(*pick));
        seen.insert(Rules::toUci(*pick));
    }
    QVERIFY2(seen.size() >= 2, "Expected weighted book selection to vary moves");
}

void BookTest::handlesMissingBook() {
    const Book book(QStringLiteral("/path/to/missing/book.bin"));
    QVERIFY(!book.isLoaded());
    QVERIFY(!book.errorString().isEmpty());
}

QTEST_MAIN(BookTest)
#include "book_test.moc"
