#pragma once
// Heavy work kept off the interface thread: preparing and writing screen images. The work runs
// on a small pool of its own (Qt's global pool stays free for the parallel image conversions Qt
// does inside it), and its result comes back on the interface thread. `done` always runs, also
// when the result is no longer wanted, so it can delete what the work wrote: an owner that went
// away or started over (a generation number) checks that itself.
#include <QCoreApplication>
#include <QMetaObject>
#include <QThreadPool>
#include <functional>
#include <memory>

namespace Background {
inline QThreadPool &pool() {
    static QThreadPool *workers = [] {
        auto *created = new QThreadPool(QCoreApplication::instance());
        created->setMaxThreadCount(2);
        created->setExpiryTimeout(10000);
        // The application object is never destroyed; let work in flight finish before exit.
        QObject::connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, created,
                         [created] { created->waitForDone(5000); });
        return created;
    }();
    return *workers;
}
// Runs `work` on the pool, then `done(result)` on the application's thread.
template <typename Result>
void run(std::function<Result()> work, std::function<void(Result)> done) {
    auto *application = QCoreApplication::instance();
    pool().start([application, work = std::move(work), done = std::move(done)] {
        auto result = std::make_shared<Result>(work());
        QMetaObject::invokeMethod(
            application, [done, result] { done(std::move(*result)); }, Qt::QueuedConnection);
    });
}
// Waits until the work started so far has finished and its results were handed over (tests).
inline void settle() {
    pool().waitForDone();
    QCoreApplication::sendPostedEvents(QCoreApplication::instance(), QEvent::MetaCall);
}
} // namespace Background
