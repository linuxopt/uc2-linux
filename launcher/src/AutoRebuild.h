#pragma once
#include <QByteArray>
#include <QObject>
#include <QSet>
#include <QString>
#include <QVariantMap>

class GameBuilder;
class GameRunner;

// After the game stops on an "indirect miss" (the lifted code jumped to an
// address discovery hadn't found; the runtime recorded it in hints.txt and
// exited with UC2RT_EXIT_INDIRECT_MISS), builds the game again with the new
// hint and starts it again, instead of leaving the player to dismiss the
// error, click "Build the game", wait and click "Play" for every address.
//
// It stops, and the normal error shows, when:
//   - the game ended any other way,
//   - the hints file didn't change (the address was already in it, or
//     couldn't be written) or the build is not out of date,
//   - the missed address is one this play session already rebuilt for,
//   - kMaxRebuilds rebuilds have already been made in this play session, or
//   - the build failed or was cancelled.
// Online games are never restarted this way: building takes minutes, and the
// match would have gone on without the player.
//
// A play session starts at play() (the Play button) and ends when the game
// ends any other way than a restart. While rebuilding, `notice` says why
// (the Play tab shows it in the build panel).
class AutoRebuild : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString notice READ notice NOTIFY noticeChanged)
public:
    // One miss costs a rebuild of a few minutes; each rebuild finds one
    // address. Five bounds an unattended run to a few rebuilds, enough for
    // the usual handful of stragglers, and a game that needs more than that
    // is better looked at than looped on. The player can go on by hand (the
    // count starts again at the next Play).
    static constexpr int kMaxRebuilds = 5;

    enum class Verdict { Rebuild, NotAMiss, Online, HintsUnchanged, BuildCurrent, Repeat, CapReached };

    // What has happened in the current play session.
    struct Session {
        int rebuilds = 0;
        QSet<QString> addresses;  // the misses already rebuilt for ("0x%08x")
    };

    // The decision, without side effects. `hintsBefore` and `hintsAfter` are
    // the contents of hints.txt when the game started and when it ended;
    // `buildStale` is whether the build stamp no longer matches. On Rebuild,
    // `address` is the missed address (the newest line added to hints.txt).
    static Verdict decide(int exitCode, bool online, const QByteArray &hintsBefore, const QByteArray &hintsAfter,
                          bool buildStale, const Session &session, QString *address = nullptr);

    AutoRebuild(GameRunner *game, GameBuilder *builder, QObject *parent = nullptr);

    QString notice() const { return m_notice; }

    // GameRunner::play, plus the rebuild-and-restart above.
    Q_INVOKABLE bool play(const QString &isoPath, bool mangohud, const QVariantMap &online = {});

signals:
    void noticeChanged();

private:
    void gameFinished(int exitCode);
    void buildFinished(bool ok);
    void setNotice(const QString &n);

    GameRunner *m_game;
    GameBuilder *m_builder;
    Session m_session;
    QString m_iso;
    bool m_mangohud = false, m_online = false;
    bool m_active = false;      // a play session started by play() is going
    bool m_rebuilding = false;  // the build in progress is ours
    QByteArray m_hintsBefore;
    QString m_notice;
};
