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
#include <cstdio>
#include <fcntl.h>
#include <linux/capability.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

extern "C" const char ranslator_search_view_start[];
extern "C" const char ranslator_search_view_end[];

namespace SearchPanel {
namespace {
SearchViewModule module;
bool tried = false;

// Chromium's own test before it chooses its sandbox (sandbox/linux/services/credentials.cc): a
// child in a new user namespace maps its user and group, drops its capabilities and can create
// one more. Ubuntu 23.10 and later let only programs with an AppArmor profile do this, which an
// AppImage does not have; Flatpak and some containers forbid it.
bool userNamespacesWork() {
    char uidMap[48];
    char gidMap[48];
    const int uidLength = std::snprintf(uidMap, sizeof uidMap, "%u %u 1\n", unsigned(::getuid()),
                                        unsigned(::getuid()));
    const int gidLength = std::snprintf(gidMap, sizeof gidMap, "%u %u 1\n", unsigned(::getgid()),
                                        unsigned(::getgid()));
    const pid_t pid = ::fork();
    if (pid < 0)
        return false;
    if (pid == 0) {
        // The parent has other threads: only async-signal-safe calls from here on.
        const auto put = [](const char *path, const char *text, int length) {
            const int fd = ::open(path, O_WRONLY | O_CLOEXEC);
            if (fd < 0)
                return false;
            const bool written = ::write(fd, text, size_t(length)) == length;
            ::close(fd);
            return written;
        };
        if (::unshare(CLONE_NEWUSER) != 0)
            ::_exit(1);
        // Kernels before 3.19 have no setgroups file and need no "deny".
        if (::access("/proc/self/setgroups", F_OK) == 0 && !put("/proc/self/setgroups", "deny", 4))
            ::_exit(1);
        if (!put("/proc/self/gid_map", gidMap, gidLength) ||
            !put("/proc/self/uid_map", uidMap, uidLength))
            ::_exit(1);
        __user_cap_header_struct header{_LINUX_CAPABILITY_VERSION_3, 0};
        __user_cap_data_struct none[_LINUX_CAPABILITY_U32S_3] = {};
        if (::syscall(SYS_capset, &header, none) != 0 || ::unshare(CLONE_NEWUSER) != 0)
            ::_exit(1);
        ::_exit(0);
    }
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0)
        if (errno != EINTR)
            return false;
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

QString load() {
    if (const QString problem = sandboxProblem(); !problem.isEmpty()) {
        sandboxUnavailable = true;
        return problem;
    }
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

QString sandboxProblem() {
    // Turned off on purpose: Qt WebEngine starts without it.
    if (qEnvironmentVariableIsSet("QTWEBENGINE_DISABLE_SANDBOX") ||
        qgetenv("QTWEBENGINE_CHROMIUM_FLAGS").contains("--no-sandbox"))
        return {};
    if (::getuid() == 0)
        return QStringLiteral("Chromium does not run as root with its sandbox");
    if (!userNamespacesWork())
        return QStringLiteral(
            "this system does not let Chromium keep web pages in its sandbox, which needs "
            "unprivileged user namespaces; QTWEBENGINE_DISABLE_SANDBOX=1 shows the results "
            "in Ranslator without it");
    return {};
}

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
