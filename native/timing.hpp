#pragma once
// Optional timing log for performance work. With RANSLATOR_TIMING=1 the steps of startup, a
// capture, a mode and a search are written to stderr ("ranslator-timing: …") with the time since
// the span began and the longest the interface thread was blocked meanwhile. Off by default:
// nothing is measured and no timer runs.
#include <QCoreApplication>
#include <QDateTime>
#include <QElapsedTimer>
#include <QString>
#include <QTimer>
#include <QtGlobal>
#include <cstdio>

namespace Timing {
inline bool enabled() {
    static const bool on = qEnvironmentVariableIntValue("RANSLATOR_TIMING") > 0;
    return on;
}
struct State {
    QElapsedTimer span, tick;
    QByteArray name;
    qint64 longestStall = 0;
    QTimer *probe = nullptr;
};
inline State &state() {
    static State current;
    return current;
}
// While a span is measured, a 2 ms timer on the interface thread notes the longest gap between
// its ticks: how long the event loop could not handle input or paint.
inline void watchStalls() {
    auto &s = state();
    if (!s.probe) {
        s.probe = new QTimer(QCoreApplication::instance());
        s.probe->setTimerType(Qt::PreciseTimer);
        s.probe->setInterval(2);
        QObject::connect(s.probe, &QTimer::timeout, s.probe, [] {
            auto &state = Timing::state();
            const qint64 gap = state.tick.restart() - 2;
            state.longestStall = qMax(state.longestStall, gap);
            // Long enough for any capture, mode or search step.
            if (state.span.elapsed() > 20000)
                state.probe->stop();
        });
    }
    s.tick.start();
    s.probe->start();
}
// Starts the span `name` (a capture, a search), restarting the stall measurement.
inline void begin(const QByteArray &name) {
    if (!enabled() || !QCoreApplication::instance())
        return;
    auto &s = state();
    s.name = name;
    s.span.start();
    s.longestStall = 0;
    watchStalls();
    std::fprintf(stderr, "ranslator-timing: %s begin\n", s.name.constData());
}
// Logs `step` of the current span: milliseconds since begin() and the longest stall so far.
inline void mark(const char *step) {
    if (!enabled())
        return;
    auto &s = state();
    if (!s.span.isValid())
        return;
    // A stall that is still going on when the step is logged counts too.
    const qint64 current = s.tick.isValid() ? s.tick.elapsed() - 2 : 0;
    std::fprintf(stderr, "ranslator-timing: %s %s %.1f ms (longest stall %lld ms)\n",
                 s.name.constData(), step, s.span.nsecsElapsed() / 1e6,
                 static_cast<long long>(qMax(s.longestStall, current)));
}
// Logs `step` with the wall clock in milliseconds, to compare with a launcher's timestamp.
inline void wallClock(const char *step) {
    if (enabled())
        std::fprintf(stderr, "ranslator-timing: %s at %lld ms since the epoch\n", step,
                     static_cast<long long>(QDateTime::currentMSecsSinceEpoch()));
}
} // namespace Timing
