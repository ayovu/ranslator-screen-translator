#pragma once
#include <QJsonObject>
#include <QObject>
#include <QSharedPointer>
#include <functional>
#ifdef Q_OS_LINUX
#include <QDBusArgument>
#include <QDBusMessage>

struct PortalShortcut {
    QString id;
    QVariantMap options;
};
Q_DECLARE_METATYPE(PortalShortcut)
Q_DECLARE_METATYPE(QList<PortalShortcut>)
QDBusArgument &operator<<(QDBusArgument &, const PortalShortcut &);
const QDBusArgument &operator>>(const QDBusArgument &, PortalShortcut &);

// A FileChooser filter, (sa(us)): its name and rules, each a glob (0) or MIME type (1) pattern.
struct PortalFilterRule {
    uint type = 0;
    QString pattern;
};
struct PortalFilter {
    QString name;
    QList<PortalFilterRule> rules;
};
Q_DECLARE_METATYPE(PortalFilterRule)
Q_DECLARE_METATYPE(QList<PortalFilterRule>)
Q_DECLARE_METATYPE(PortalFilter)
Q_DECLARE_METATYPE(QList<PortalFilter>)
QDBusArgument &operator<<(QDBusArgument &, const PortalFilterRule &);
const QDBusArgument &operator>>(const QDBusArgument &, PortalFilterRule &);
QDBusArgument &operator<<(QDBusArgument &, const PortalFilter &);
const QDBusArgument &operator>>(const QDBusArgument &, PortalFilter &);
#endif

namespace FileChooser {
struct Request;
}

class Portal : public QObject {
    Q_OBJECT
  public:
    explicit Portal(QObject *parent = nullptr);
    ~Portal() override;
    void cancelRequests();
    void cancelScreenshots();
    void screenshot(std::function<void(QString, QString)> done, const QString &mode = "picker");
    void setAutostart(bool enabled, std::function<void(bool, QString)> done,
                      int timeoutMs = 120000);
    void bindShortcuts(const QJsonObject &config, std::function<void(QString)> triggered,
                       std::function<void(QString)> error);
    // Asks the FileChooser portal (OpenFile or SaveFile) for a file; the desktop shows the dialog
    // in its own process, on top of `parentWindow` (a portal window identifier, or empty).
    // `done` gets 0 and the chosen local path, 1 when the user cancelled, or 2 and an error when
    // no portal showed the dialog. There is no time limit. The returned function closes the
    // dialog; `done` is not called after it.
    std::function<void()> chooseFile(const QString &parentWindow,
                                     const FileChooser::Request &request,
                                     std::function<void(uint, QString)> done);
    // The portal options for `request`: filters, folder and suggested name.
    static QVariantMap fileChooserOptions(const FileChooser::Request &request);

#ifdef Q_OS_LINUX
  private:
    using Reply = std::function<void(uint, QVariantMap)>;
    struct Request {
        QString path, interface;
        Reply reply;
        bool active = true;
    };
    QHash<QString, QSharedPointer<Request>> pending;
    QHash<QString, QPair<uint, QVariantMap>> earlyResponses;
    QString session;
    bool capturing = false;
    quint64 shortcutGeneration = 0, screenshotGeneration = 0;
    std::function<void(QString)> trigger;
    // A timeout of 0 waits for the response as long as the request is open.
    QSharedPointer<Request> request(QString interface, QString method, QVariantList args,
                                    Reply reply, int timeoutMs = 120000);
    void finish(const QSharedPointer<Request> &, uint code, const QVariantMap &results);
    void cancelInterface(const QString &interface);
  private slots:
    void response(uint code, const QVariantMap &results, const QDBusMessage &message);
    void activated(const QDBusObjectPath &session, const QString &id, qulonglong timestamp,
                   const QVariantMap &options);
#endif
};
