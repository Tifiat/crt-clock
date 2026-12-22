#include "keyboard_activity.hpp"
#include "playback_monitor.hpp"
#include <QDBusConnection>
#include <QDBusMessage>
#include <QProcess>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QTest>
#include <X11/Xlib.h>
#include <X11/keysym.h>
#include <X11/extensions/XTest.h>

static const QString path = QStringLiteral("/org/mpris/MediaPlayer2");
static const QString iface = QStringLiteral("org.mpris.MediaPlayer2.Player");

class TestPlayer final : public QObject {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.mpris.MediaPlayer2.Player")
    Q_PROPERTY(QString PlaybackStatus READ playback)
public:
    explicit TestPlayer(const QString &id)
        : bus(QDBusConnection::connectToBus(QDBusConnection::SessionBus, id)),
          service(QStringLiteral("org.mpris.MediaPlayer2.") + id) {}

    bool publish() {
        return bus.registerObject(path, this, QDBusConnection::ExportAllProperties)
            && bus.registerService(service);
    }

    QString playback() const {
        ++reads;
        return status;
    }

    bool change(const QString &value, bool invalidate = false) {
        status = value;
        auto event = QDBusMessage::createSignal(
            path, "org.freedesktop.DBus.Properties", "PropertiesChanged");
        QVariantMap changed;
        QStringList invalidated;
        if (invalidate) invalidated << "PlaybackStatus";
        else changed.insert("PlaybackStatus", status);
        event << iface << changed << invalidated;
        return bus.send(event);
    }

    QDBusConnection bus;
    QString service;
    QString status = "Playing";
    mutable int reads = 0;
};

class ActivityTests final : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() {
        QVERIFY2(qEnvironmentVariableIsSet("CRT_ISOLATED_XVFB"),
                 "Run through CTest on its private display and session bus");
    }

    void quietWidget() {
        // Exercise the real event loop, not just the deadline arithmetic.
        QTemporaryDir home;
        QVERIFY(home.isValid());
        QProcess process;
        auto env = QProcessEnvironment::systemEnvironment();
        env.insert("CRT_CLOCK_PROFILE", "1");
        env.insert("XDG_CONFIG_HOME", home.path());
        env.insert("TMPDIR", home.path());
        env.insert("QT_QPA_PLATFORM", "xcb");
        process.setProcessEnvironment(env);
        process.setProcessChannelMode(QProcess::MergedChannels);
        process.start(QCoreApplication::applicationDirPath() + "/crt-clock", QStringList{});
        QVERIFY(process.waitForStarted());
        QByteArray log;
        QElapsedTimer elapsed;
        elapsed.start();
        while (!log.contains("[crt-clock perf]") && elapsed.elapsed() < 10000 &&
               process.state() == QProcess::Running) {
            process.waitForReadyRead(200);
            log += process.readAll();
        }
        process.terminate();
        if (!process.waitForFinished(2000)) {
            process.kill();
            process.waitForFinished();
        }
        log += process.readAll();
        qInfo().noquote() << log;
        const auto report = QRegularExpression(
            R"(redraws=(\d+) ticks=(\d+) xi2=true)").match(QString::fromUtf8(log));
        QVERIFY(report.hasMatch());
        // The first story starts at 8.5s, the earliest ripple at 6.5s.
        // Over 6 seconds the old timer woke 150 times even when idle.
        QVERIFY(report.captured(1).toInt() >= 8);
        QVERIFY(report.captured(2).toInt() < 30);
    }

    void typingAndCalibration() {
        unsigned presses = 0, shortcuts = 0;
        KeyboardActivity keyboard([&] { ++shortcuts; },
                                  [&](unsigned count) { presses += count; });
        QVERIFY(keyboard.usesXInput2());
        std::unique_ptr<Display, decltype(&XCloseDisplay)> d(XOpenDisplay(nullptr), XCloseDisplay);
        QVERIFY(d);
        const auto key = [&](KeySym sym, bool down) {
            XTestFakeKeyEvent(d.get(), XKeysymToKeycode(d.get(), sym), down, CurrentTime);
        };
        const auto tap = [&](KeySym sym) { key(sym, true); key(sym, false); };
        keyboard.setEnabled(true);
        QTest::qWait(50);
        tap(XK_Shift_L);
        tap(XK_Control_L);
        tap(XK_a);
        tap(XK_b);
        XSync(d.get(), False);
        QTRY_COMPARE_WITH_TIMEOUT(presses, 2u, 1000);
        keyboard.setEnabled(false);
        QTest::qWait(50);
        tap(XK_z);
        key(XK_Super_L, true);
        key(XK_Shift_L, true);
        tap(XK_c);
        key(XK_Shift_L, false);
        key(XK_Super_L, false);
        XSync(d.get(), False);
        QTRY_COMPARE_WITH_TIMEOUT(shortcuts, 1u, 1000);
        QCOMPARE(presses, 2u);
        keyboard.setEnabled(true);
        QTest::qWait(50);
        tap(XK_a);
        XSync(d.get(), False);
        QTRY_COMPARE_WITH_TIMEOUT(presses, 3u, 1000);
    }

    void playerLifecycle() {
        TestPlayer first("First");
        QVERIFY(first.publish());
        PlaybackMonitor monitor;
        QTRY_VERIFY_WITH_TIMEOUT(monitor.playing(), 2000);
        QCOMPARE(first.reads, 1);
        QVERIFY(first.change("Paused"));
        QTRY_VERIFY_WITH_TIMEOUT(!monitor.playing(), 1000);
        QCOMPARE(first.reads, 1);
        TestPlayer second("Second");
        QVERIFY(second.publish());
        QTRY_VERIFY_WITH_TIMEOUT(monitor.playing(), 2000);
        QVERIFY(first.change("Playing", true));
        QTRY_COMPARE_WITH_TIMEOUT(first.reads, 2, 1500);
        QTest::qWait(100);
        QVERIFY(second.bus.unregisterService(second.service));
        QTest::qWait(100);
        QVERIFY(monitor.playing());
        QVERIFY(first.change("Stopped"));
        QTRY_VERIFY_WITH_TIMEOUT(!monitor.playing(), 1000);
        QVERIFY(second.bus.registerService(second.service));
        QTRY_VERIFY_WITH_TIMEOUT(monitor.playing(), 2000);
        // Wait beyond the old polling cycle. No property reads are due.
        QTest::qWait(3100);
        QCOMPARE(first.reads, 2);
        QCOMPARE(second.reads, 2);
        QVERIFY(second.bus.unregisterService(second.service));
        QTRY_VERIFY_WITH_TIMEOUT(!monitor.playing(), 1000);
    }
};

QTEST_GUILESS_MAIN(ActivityTests)
#include "activity_test.moc"
