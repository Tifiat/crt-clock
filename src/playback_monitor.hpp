#pragma once
#include <QDBusServiceWatcher>
#include <QHash>
#include <QSet>

class MprisPlayer;

// One monitor per enabled widget. Any playing MPRIS player enables music.
class PlaybackMonitor final : public QObject {
    Q_OBJECT
public:
    explicit PlaybackMonitor(QObject *parent = nullptr);
    [[nodiscard]] bool playing() const { return playing_; }

signals:
    void playingChanged(bool playing);

private:
    void add(const QString &name);
    void updatePlaying();

    QDBusServiceWatcher services_;
    QHash<QString, MprisPlayer *> players_;
    QSet<QString> changedDuringScan_;
    bool scanning_ = true;
    bool playing_ = false;
};
