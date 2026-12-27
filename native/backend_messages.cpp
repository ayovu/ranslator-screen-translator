#include "backend_messages.hpp"
#include <QCoreApplication>
#include <QList>
#include <QRegularExpression>
#include <algorithm>

namespace {
constexpr char context[] = "Messages";

struct Pattern {
    QRegularExpression expression;
    const char *source;
    qsizetype literal;
};

const QList<Pattern> &patterns() {
    static const QList<Pattern> result = [] {
        static const QRegularExpression placeholder("%([1-9][0-9]?)");
        QList<Pattern> list;
        for (int index = 0; index < BackendMessages::count; ++index) {
            const QString source = QString::fromUtf8(BackendMessages::sources[index]);
            QString expression = "^";
            qsizetype last = 0, literal = 0;
            for (auto it = placeholder.globalMatch(source); it.hasNext();) {
                const auto match = it.next();
                const auto text = source.mid(last, match.capturedStart() - last);
                expression += QRegularExpression::escape(text) + "(.*?)";
                literal += text.size();
                last = match.capturedEnd();
            }
            if (last == 0)
                continue; // Not a formatted message; the exact lookup covers it.
            expression += QRegularExpression::escape(source.mid(last)) + "$";
            literal += source.size() - last;
            // Too little fixed text would match unrelated messages.
            if (literal < 12)
                continue;
            list.append(
                {QRegularExpression(expression, QRegularExpression::DotMatchesEverythingOption),
                 BackendMessages::sources[index], literal});
        }
        // The most specific pattern wins when several match.
        std::stable_sort(list.begin(), list.end(),
                         [](const Pattern &a, const Pattern &b) { return a.literal > b.literal; });
        return list;
    }();
    return result;
}

QString translateText(const QString &text, int depth) {
    if (text.trimmed().isEmpty() || depth > 3)
        return text;
    const auto exact = QCoreApplication::translate(context, text.toUtf8().constData());
    if (exact != text)
        return exact;
    static const QRegularExpression placeholder("%([1-9][0-9]?)");
    for (const auto &pattern : patterns()) {
        const auto match = pattern.expression.match(text);
        if (!match.hasMatch())
            continue;
        const auto translated = QCoreApplication::translate(context, pattern.source);
        if (translated == QLatin1String(pattern.source))
            return text; // No catalog entry: keep the original wording.
        // Insert values in one pass, so a value containing "%2" is never expanded again.
        QString result;
        qsizetype last = 0;
        for (auto it = placeholder.globalMatch(translated); it.hasNext();) {
            const auto token = it.next();
            result += translated.mid(last, token.capturedStart() - last);
            const int index = token.captured(1).toInt();
            result += index <= match.lastCapturedIndex()
                          ? translateText(match.captured(index), depth + 1)
                          : token.captured();
            last = token.capturedEnd();
        }
        return result + translated.mid(last);
    }
    return text;
}
} // namespace

QString BackendMessages::translate(const QString &text) { return translateText(text, 0); }

QJsonObject BackendMessages::translate(QJsonObject message) {
    static const QStringList statusTypes{"error",
                                         "busy",
                                         "config_error",
                                         "capability",
                                         "packs_progress",
                                         "screen_translate_error",
                                         "visual_search_error",
                                         "dictate_error",
                                         "pronounce_error",
                                         "pronounce_download_progress",
                                         "vocab_error",
                                         "vocab_connection"};
    // Only status and error lines: "text" of other messages is user content or a translation.
    // value() and insert(), never operator[] for reading: on a non-const QJsonObject it inserts
    // missing keys as null, and an added "error": null marks successful results as failed.
    if (statusTypes.contains(message.value("type").toString()) && message.value("text").isString())
        message.insert("text", translate(message.value("text").toString()));
    if (message.value("error").isString())
        message.insert("error", translate(message.value("error").toString()));
    // Why Automatic mode used another engine for this translation.
    if (message.value("notice").isString())
        message.insert("notice", translate(message.value("notice").toString()));
    return message;
}
