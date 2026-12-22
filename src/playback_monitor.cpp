#include "playback_monitor.hpp"
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusVariant>
#include <QTimer>
#include <algorithm>

namespace {
const auto prefix = QStringLiteral("org.mpris.MediaPlayer2.");
const auto path = QStringLiteral("/org/mpris/MediaPlayer2");
const auto properties = QStringLiteral("org.freedesktop.DBus.Properties");
const auto playerInterface = QStringLiteral("org.mpris.MediaPlayer2.Player");
const auto status = QStringLiteral("PlaybackStatus");
}

// One subscription per well-known name. Replacing the owner destroys the
// old receiver along with any outstanding requests for that player.
class MprisPlayer final : public QObject {
    Q_OBJECT
public:
    MprisPlayer(const QString &name, QObject *parent) : QObject(parent), name_(name) {
        QDBusConnection::sessionBus().connect(
            name, path, properties, QStringLiteral("PropertiesChanged"),
            QStringList{playerInterface}, QStringLiteral("sa{sv}as"), this,
            SLOT(changed(QString,QVariantMap,QStringList)));
        refresh();
    }
    bool playing() const { return playing_; }

signals:
    void stateChanged();

private slots:
    void changed(const QString &interface, const QVariantMap &values,
                 const QStringList &invalidated) {
        if (interface != playerInterface) return;
        if (values.contains(status)) {
            ++revision_; // A signal supersedes a pending Get.
            apply(values.value(status).toString());
        } else if (invalidated.contains(status)) {
            refresh();
        }
    }

private:
    void apply(const QString &value) {
        const bool next = value == QStringLiteral("Playing");
        if (playing_ == next) return;
        playing_ = next;
        emit stateChanged();
    }

    void refresh(bool retry = true) {
        auto get = QDBusMessage::createMethodCall(name_, path, properties, QStringLiteral("Get"));
        get.setAutoStartService(false);
        get << playerInterface << status;
        const auto revision = ++revision_;
        auto *call = new QDBusPendingCallWatcher(
            QDBusConnection::sessionBus().asyncCall(get, 1500), this);
        connect(call, &QDBusPendingCallWatcher::finished, this, [this, revision, retry, call] {
            call->deleteLater();
            if (revision != revision_) return;
            const QDBusPendingReply<QDBusVariant> reply = *call;
            if (reply.isValid()) {
                apply(reply.value().variant().toString());
            } else if (retry) {
                // Some players acquire the name just before exporting the object.
                QTimer::singleShot(500, this, [this, revision] {
                    if (revision == revision_) refresh(false);
                });
            } else {
                apply({});
            }
        });
    }

    const QString name_;
    quint64 revision_ = 0;
    bool playing_ = false;
};

PlaybackMonitor::PlaybackMonitor(QObject *parent)
    : QObject(parent), services_(QStringLiteral("org.mpris.MediaPlayer2*"),
                                 QDBusConnection::sessionBus(),
                                 QDBusServiceWatcher::WatchForOwnerChange) {
    connect(&services_, &QDBusServiceWatcher::serviceOwnerChanged, this,
            [this](const QString &name, const QString &, const QString &owner) {
        if (!name.startsWith(prefix)) return;
        if (scanning_) changedDuringScan_.insert(name);
        delete players_.take(name);
        if (!owner.isEmpty()) add(name);
        updatePlaying();
    });

    // Subscribe before the one-time snapshot. A concurrent exit or restart
    // must not be undone by an older ListNames reply.
    const auto list = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.DBus"), QStringLiteral("/org/freedesktop/DBus"),
        QStringLiteral("org.freedesktop.DBus"), QStringLiteral("ListNames"));
    auto *call = new QDBusPendingCallWatcher(QDBusConnection::sessionBus().asyncCall(list), this);
    connect(call, &QDBusPendingCallWatcher::finished, this, [this, call] {
        call->deleteLater();
        const QDBusPendingReply<QStringList> names = *call;
        if (names.isValid()) {
            const QStringList snapshot = names.value();
            for (const auto &name : snapshot) {
                if (name.startsWith(prefix) && !changedDuringScan_.contains(name)) add(name);
            }
        }
        changedDuringScan_.clear();
        scanning_ = false;
    });
}

void PlaybackMonitor::add(const QString &name) {
    auto *player = new MprisPlayer(name, this);
    players_.insert(name, player);
    connect(player, &MprisPlayer::stateChanged, this, &PlaybackMonitor::updatePlaying);
}

void PlaybackMonitor::updatePlaying() {
    const bool any = std::any_of(players_.cbegin(), players_.cend(),
                                 [](const auto *player) { return player->playing(); });
    if (playing_ == any) return;
    playing_ = any;
    emit playingChanged(any);
}

#include "playback_monitor.moc"
