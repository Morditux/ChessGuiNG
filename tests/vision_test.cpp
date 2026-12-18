#include <QImage>
#include <QSignalSpy>
#include <QTest>

#include <optional>
#include <stdexcept>

#include "boarddetector.h"
#include "fenrecognizer.h"
#include "visionworker.h"

class VisionTest : public QObject {
    Q_OBJECT

private slots:
    void testDetectorRejectsInvalidImage();
    void testWorkerReportsEmptyImage();
    void testRecognizerLoadsModel();
    void testResolveOrientationHeuristic();
    void testRecognizesScreenshotWhenProvided();
};

void VisionTest::testDetectorRejectsInvalidImage() {
    BoardDetector detector;
    QVERIFY(detector.detect(QImage()).empty());
}

void VisionTest::testWorkerReportsEmptyImage() {
    VisionWorker worker(QString{});
    QSignalSpy finishedSpy(&worker, &VisionWorker::finished);

    // Same-thread invocation: the worker emits its result synchronously.
    QMetaObject::invokeMethod(&worker, [&worker] {
        worker.processImage(QImage(), 42);
    });

    QCOMPARE(finishedSpy.count(), 1);
    const auto result = finishedSpy.first().at(0).value<VisionResult>();
    QCOMPARE(result.requestId, quint64(42));
    QVERIFY(!result.result.has_value());
    QVERIFY(result.errorMessage.contains(QStringLiteral("image is empty")));
}

void VisionTest::testRecognizerLoadsModel() {
#ifdef CHESSGUI_SOURCE_MODEL_PATH
    FenRecognizer recognizer(QString::fromLocal8Bit(CHESSGUI_SOURCE_MODEL_PATH));
    QVERIFY2(recognizer.isReady(), qPrintable(recognizer.errorString()));

    BoardDetector::Candidate candidate;
    candidate.rect = QRect(0, 0, 256, 256);

    bool threw = false;
    try {
        (void)recognizer.recognize(QImage(), candidate);
    } catch (const std::runtime_error &) {
        threw = true;
    }
    QVERIFY(threw);
#else
    QSKIP("No model path was configured");
#endif
}

void VisionTest::testResolveOrientationHeuristic() {
    FenRecognizer::Orientation orientation = FenRecognizer::Orientation::Flipped180;

    // Starting position: White at bottom stays Auto; Black at bottom flips 180°.
    const QString start = QStringLiteral("rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR");
    QCOMPARE(FenRecognizer::resolveOrientation(start, &orientation), start);
    QCOMPARE(orientation, FenRecognizer::Orientation::Auto);

    const QString startFlipped = FenRecognizer::flipPlacement(start);
    QCOMPARE(startFlipped,
             QStringLiteral("RNBKQBNR/PPPPPPPP/8/8/8/8/pppppppp/rnbkqbnr"));
    QCOMPARE(FenRecognizer::resolveOrientation(startFlipped, &orientation), start);
    QCOMPARE(orientation, FenRecognizer::Orientation::Flipped180);

    // Endgame where White's advanced passed pawn on h7 raises White's average
    // pawn rank above Black's (6.0 vs 5.5): must NOT flip when White is at bottom.
    const QString endgame = QStringLiteral("5k2/q6P/4p3/1P2p3/4K3/8/8/8");
    QCOMPARE(FenRecognizer::resolveOrientation(endgame, &orientation), endgame);
    QCOMPARE(orientation, FenRecognizer::Orientation::Auto);

    // The exact same endgame viewed from Black's perspective should flip back.
    const QString endgameFlipped = FenRecognizer::flipPlacement(endgame);
    QCOMPARE(endgameFlipped, QStringLiteral("8/8/8/3K4/3p2P1/3p4/P6q/2k5"));
    QCOMPARE(FenRecognizer::resolveOrientation(endgameFlipped, &orientation), endgame);
    QCOMPARE(orientation, FenRecognizer::Orientation::Flipped180);

    // Two white passed pawns on the 7th rank with kings on home ranks stay Auto.
    const QString twoPassed = QStringLiteral("5k2/6PP/8/8/8/8/8/4K3");
    QCOMPARE(FenRecognizer::resolveOrientation(twoPassed, &orientation), twoPassed);
    QCOMPARE(orientation, FenRecognizer::Orientation::Auto);

    // Ambiguous endgame with crossed kings and pawns near the center stays Auto
    // rather than spuriously inverting the board.
    const QString ambiguous = QStringLiteral("8/6P1/5K2/4k3/3p4/8/8/8");
    QCOMPARE(FenRecognizer::resolveOrientation(ambiguous, &orientation), ambiguous);
    QCOMPARE(orientation, FenRecognizer::Orientation::Auto);

    // Pawnless position clearly viewed from Black's perspective (kings on home
    // ranks with home rook alignment on d8/h8) still flips to White at bottom.
    const QString pawnlessFlipped = QStringLiteral("3K3R/8/8/8/8/8/8/3k4");
    QCOMPARE(FenRecognizer::resolveOrientation(pawnlessFlipped, &orientation),
             QStringLiteral("4k3/8/8/8/8/8/8/R3K3"));
    QCOMPARE(orientation, FenRecognizer::Orientation::Flipped180);

    // Round-trip sanity check.
    QCOMPARE(FenRecognizer::flipPlacement(FenRecognizer::flipPlacement(endgame)),
             endgame);
}

void VisionTest::testRecognizesScreenshotWhenProvided() {
    const QString path = qEnvironmentVariable("CHESSGUI_SAMPLE_IMAGE");
    if (path.isEmpty()) {
        QSKIP("Set CHESSGUI_SAMPLE_IMAGE to run the end-to-end screenshot check");
    }

    const QImage image(path);
    QVERIFY2(!image.isNull(), qPrintable(path));

    FenRecognizer recognizer(QString::fromLocal8Bit(CHESSGUI_SOURCE_MODEL_PATH));
    QVERIFY2(recognizer.isReady(), qPrintable(recognizer.errorString()));

    BoardDetector detector;
    const auto candidates = detector.detect(image);
    QVERIFY(!candidates.empty());

    std::optional<FenRecognizer::Result> best;
    for (const auto &candidate : candidates) {
        const auto result = recognizer.recognize(image, candidate);
        if (!best.has_value() || result.meanConfidence > best->meanConfidence) {
            best = result;
        }
    }

    QVERIFY(best.has_value());
    QVERIFY(best->fen.split(QChar(' '), Qt::SkipEmptyParts).size() == 6);
    QVERIFY(best->fen.contains(QChar('K')));
    QVERIFY(best->fen.contains(QChar('k')));
    qInfo().noquote() << "Detected FEN:" << best->fen
                      << "confidence:" << best->meanConfidence;
}

QTEST_MAIN(VisionTest)
#include "vision_test.moc"
