// The module side of search_view.hpp: what search_view.cpp uses of Ranslator comes through the
// host's functions, and the view goes back through ranslator_search_view_install. Everything
// else in the module stays hidden from Ranslator.
#include "i18n.hpp"
#include "search_view.hpp"

namespace {
const SearchViewHost *host = nullptr;
}

namespace SearchPanel {
QString phoneUserAgent(const QString &agent) { return host->phoneUserAgent(agent); }
QString acceptLanguage(const QString &locale) { return host->acceptLanguage(locale); }
void releaseViews() { host->releaseViews(); }
bool readProxyCredentials(QString &user, QString &password) {
    return host->proxyCredentials && host->proxyCredentials(user, password);
}
} // namespace SearchPanel

namespace I18n {
QString interfaceLanguage() { return host->interfaceLanguage(); }
} // namespace I18n

extern "C" Q_DECL_EXPORT void ranslator_search_view_install(const SearchViewHost *from,
                                                            SearchViewModule *module) {
    host = from;
    module->create = SearchPanel::createWebView;
    module->clearData = SearchPanel::clearWebData;
}
