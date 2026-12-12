// Loads the embedded web view module (search_view.hpp) with the first search. The module's bytes
// are part of Ranslator's executable (search_view_embed.cpp, generated); they go to an anonymous
// in-memory file that the dynamic loader opens, so nothing is written to disk and the module
// always matches the executable. If it cannot be loaded, the panel is unavailable from then on
// and Search image opens the browser.
#include "i18n.hpp"
#include "search_view.hpp"
#include "timing.hpp"

#include <QCoreApplication>
#include <QLibrary>
#include <QMetaObject>
#include <cerrno>
#include <sys/mman.h>
#include <unistd.h>

extern "C" const char ranslator_search_view_start[];
extern "C" const char ranslator_search_view_end[];

namespace SearchPanel {
namespace {
SearchViewModule module;
bool tried = false;

QString load() {
    const char *data = ranslator_search_view_start;
    const qsizetype size = ranslator_search_view_end - ranslator_search_view_start;
    const int fd = ::memfd_create("ranslator-search-view", MFD_CLOEXEC);
    if (fd < 0)
        return QStringLiteral("memfd_create failed: %1").arg(qt_error_string(errno));
    qsizetype written = 0;
    while (written < size) {
        const auto count = ::write(fd, data + written, size_t(size - written));
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0) {
            const auto error = qt_error_string(errno);
            ::close(fd);
            return QStringLiteral("could not write the module: %1").arg(error);
        }
        written += count;
    }
    // Qt WebEngine cannot be unloaded; the module stays for the rest of the run.
    QLibrary library(QStringLiteral("/proc/self/fd/%1").arg(fd));
    library.setLoadHints(QLibrary::PreventUnloadHint);
    const bool loaded = library.load();
    // The loader keeps its own mapping; the file is no longer needed.
    ::close(fd);
    if (!loaded)
        return library.errorString();
    const auto install =
        reinterpret_cast<SearchViewInstall>(library.resolve(searchViewInstallSymbol));
    if (!install)
        return library.errorString();
    static const SearchViewHost host{phoneUserAgent, acceptLanguage, I18n::interfaceLanguage,
                                     releaseViews, readProxyCredentials};
    install(&host, &module);
    return module.create ? QString() : QStringLiteral("the module has no view");
}
} // namespace

bool loadWebView() {
    if (std::exchange(tried, true))
        return module.create;
    const QString error = load();
    Timing::mark("search view module loaded");
    if (error.isEmpty())
        return true;
    qWarning("Ranslator: could not load the search results view (%s). Search image opens the "
             "browser instead.",
             qPrintable(error));
    // available() turns false: overlays opened from now on send searches to the browser. Not
    // from within a call of createView itself.
    QMetaObject::invokeMethod(qApp, [] { createView = nullptr; }, Qt::QueuedConnection);
    return false;
}

std::function<View *(QWidget *)> createView = [](QWidget *parent) -> View * {
    return loadWebView() ? module.create(parent) : nullptr;
};
std::function<void()> clearData = [] {
    if (module.clearData)
        return module.clearData();
    // Not loaded: the files can simply go, without loading the web engine.
    QDir(webStoragePath()).removeRecursively();
    QDir(webCachePath()).removeRecursively();
};
} // namespace SearchPanel
