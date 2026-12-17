#include "AutoRebuild.h"

#include <QFile>
#include <QList>

#include "GameBuilder.h"
#include "GamePaths.h"
#include "GameRunner.h"
#include "uc2rt/exit_codes.h"

namespace {

QByteArray readHints() {
    QFile f(GamePaths::resolve().hints);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

QList<QByteArray> lines(const QByteArray &text) {
    QList<QByteArray> l;
    for (const QByteArray &s : text.split('\n'))
        if (!s.trimmed().isEmpty()) l << s.trimmed().toLower();
    return l;
}

}  // namespace

AutoRebuild::Verdict AutoRebuild::decide(int exitCode, bool online, const QByteArray &hintsBefore,
                                         const QByteArray &hintsAfter, bool buildStale, const Session &session,
                                         QString *address) {
    if (exitCode != UC2RT_EXIT_INDIRECT_MISS) return Verdict::NotAMiss;
    if (online) return Verdict::Online;
    // The runtime appends a line per new address; one that was already there
    // adds nothing.
    const QList<QByteArray> before = lines(hintsBefore), after = lines(hintsAfter);
    QString added;
    for (const QByteArray &l : after)
        if (!before.contains(l)) added = QString::fromLatin1(l);
    if (added.isEmpty()) return Verdict::HintsUnchanged;
    if (!buildStale) return Verdict::BuildCurrent;
    if (session.addresses.contains(added)) return Verdict::Repeat;
    if (session.rebuilds >= kMaxRebuilds) return Verdict::CapReached;
    if (address) *address = added;
    return Verdict::Rebuild;
}

AutoRebuild::AutoRebuild(GameRunner *game, GameBuilder *builder, QObject *parent)
    : QObject(parent), m_game(game), m_builder(builder) {
    connect(m_game, &GameRunner::finished, this, [this](int code, bool) { gameFinished(code); });
    connect(m_builder, &GameBuilder::finished, this, &AutoRebuild::buildFinished);
}

bool AutoRebuild::play(const QString &isoPath, bool mangohud, const QVariantMap &online) {
    if (m_game->running() || m_rebuilding) return false;
    m_session = {};
    m_iso = isoPath;
    m_mangohud = mangohud;
    m_online = !online.isEmpty();
    m_hintsBefore = readHints();
    m_active = m_game->play(isoPath, mangohud, online);
    return m_active;
}

void AutoRebuild::gameFinished(int exitCode) {
    if (!m_active) return;
    m_active = false;
    m_builder->refresh();  // the new hint makes the build out of date
    QString address;
    if (decide(exitCode, m_online, m_hintsBefore, readHints(), m_builder->needed(), m_session, &address) !=
        Verdict::Rebuild)
        return;
    m_session.addresses.insert(address);
    ++m_session.rebuilds;
    setNotice(tr("The game reached code it hadn't built yet (%1). Rebuilding with it and restarting "
                 "(automatic rebuild %2 of up to %3).")
                  .arg(address)
                  .arg(m_session.rebuilds)
                  .arg(kMaxRebuilds));
    m_rebuilding = true;
    if (!m_builder->build(m_iso)) {  // its error says why
        m_rebuilding = false;
        setNotice(QString());
    }
}

void AutoRebuild::buildFinished(bool ok) {
    if (!m_rebuilding) return;
    m_rebuilding = false;
    setNotice(QString());
    if (!ok) return;  // the builder's error (or the cancel) stands
    m_hintsBefore = readHints();
    m_active = m_game->play(m_iso, m_mangohud);
}

void AutoRebuild::setNotice(const QString &n) {
    if (n == m_notice) return;
    m_notice = n;
    emit noticeChanged();
}
