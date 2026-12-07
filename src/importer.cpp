#include "importer.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLibrary>
#include <QProcess>
#include <QSet>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QSqlDatabase>
#include <QSqlDriver>
#include <QSqlQuery>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QUrl>

namespace {

QString tr(const QString &text) {
    return QCoreApplication::translate("DeckImport", text.toUtf8().constData());
}

template <typename Replacement>
QString replaceRegex(const QString &text, const QRegularExpression &expression, Replacement replacement) {
    QString out;
    qsizetype last = 0;
    auto matches = expression.globalMatch(text);
    while (matches.hasNext()) {
        const auto match = matches.next();
        out += text.mid(last, match.capturedStart() - last) + replacement(match);
        last = match.capturedEnd();
    }
    return out + text.mid(last);
}

// Splits on record boundaries that are outside quotes. A quoted Answer may
// contain the delimiter and continuation newlines, so splitting the file on
// '\n' first would turn one row into several bogus Cards.
QStringList splitRecords(const QString &text) {
    QStringList rows;
    QString row;
    bool quoted = false;
    for (int i = 0; i < text.size(); ++i) {
        const QChar ch = text.at(i);
        if (ch == '"') {
            // Keep the raw spelling: splitDelimited() collapses doubled quotes.
            row += ch;
            if (quoted && i + 1 < text.size() && text.at(i + 1) == '"') {
                row += text.at(++i);
            } else {
                quoted = !quoted;
            }
        } else if ((ch == '\n' || ch == '\r') && !quoted) {
            if (ch == '\r' && i + 1 < text.size() && text.at(i + 1) == '\n')
                ++i;
            if (!row.isEmpty())
                rows << row;
            row.clear();
        } else {
            row += ch;
        }
    }
    if (!row.isEmpty())
        rows << row;
    return rows;
}

QStringList splitDelimited(const QString &line, QChar delimiter) {
    QStringList cells;
    QString cell;
    bool quoted = false;
    for (int i = 0; i < line.size(); ++i) {
        const QChar ch = line.at(i);
        if (ch == '"') {
            if (quoted && i + 1 < line.size() && line.at(i + 1) == '"') {
                cell += '"';
                ++i;
            } else {
                quoted = !quoted;
            }
        } else if (ch == delimiter && !quoted) {
            cells << cell;
            cell.clear();
        } else {
            cell += ch;
        }
    }
    cells << cell;
    return cells;
}

QString decodeEntities(const QString &text) {
    QString out = text;
    out.replace("&nbsp;", QChar(0x00A0));
    out.replace("&amp;", "&");
    out.replace("&lt;", "<");
    out.replace("&gt;", ">");
    out.replace("&quot;", "\"");
    out.replace("&apos;", "'");
    out.replace("&#39;", "'");
    static const QRegularExpression numeric(R"re(&#(?:x([0-9a-fA-F]+)|([0-9]+));)re");
    out = replaceRegex(out, numeric, [](const QRegularExpressionMatch &match) {
        bool ok = false;
        const int code =
            match.captured(1).isEmpty() ? match.captured(2).toInt(&ok, 10) : match.captured(1).toInt(&ok, 16);
        return ok && code > 0 && code <= 0x10ffff ? QString(QChar(code)) : match.captured();
    });
    // Anki cloze hints are written as {{c1::answer::hint}}; our deck format
    // keeps just the answer so the plain-text source stays easy to edit.
    static const QRegularExpression clozeHint(R"re(\{\{(c\d+::[^:]+)::[^}]*\}\})re");
    out = replaceRegex(out, clozeHint, [](const QRegularExpressionMatch &match) {
        return QStringLiteral("{{%1}}").arg(match.captured(1));
    });
    return out;
}

// An empty src has no picture to show. Keep the alt text when there is one;
// otherwise drop the tag instead of leaving literal markup in the study view.
QString imageFallback(const QString &tag) {
    static const QRegularExpression source(QStringLiteral("\\bsrc\\s*=\\s*[\"']([^\"']*)[\"']"),
                                           QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression altPattern(QStringLiteral("\\balt\\s*=\\s*[\"']([^\"']*)[\"']"),
                                               QRegularExpression::CaseInsensitiveOption);
    const auto src = source.match(tag);
    if (src.hasMatch() && !src.captured(1).trimmed().isEmpty())
        return tag;
    const auto altText = altPattern.match(tag);
    return altText.hasMatch() ? altText.captured(1) : QString();
}

QString stripHtml(const QString &html) {
    QString text = html;
    text.replace(QRegularExpression(R"re(<br\s*/?>)re"), "\n");
    // Omacards does not play Anki audio, so keep the tags out of the study
    // text instead of showing literal [sound:...] markers.
    text.remove(QRegularExpression(R"re(\[sound:[^\]]+\])re"));
    // Keep image tags so imported media can still be shown in the RichText
    // study view; replace them with markers while the other tags are removed.
    QVector<QString> images;
    static const QRegularExpression imageTag(R"re(<img\b[^>]*>)re", QRegularExpression::CaseInsensitiveOption);
    QString marked;
    int last = 0;
    auto matches = imageTag.globalMatch(text);
    while (matches.hasNext()) {
        const auto match = matches.next();
        marked += text.mid(last, match.capturedStart() - last);
        const QString tag = match.captured();
        const QString fallback = imageFallback(tag);
        if (fallback == tag) {
            images << tag;
            marked += QString("\x01%1\x02").arg(images.size() - 1);
        } else {
            marked += fallback;
        }
        last = match.capturedEnd();
    }
    marked += text.mid(last);
    marked.replace(QRegularExpression(R"re(<[^>]+>)re"), "");
    text = decodeEntities(marked);
    for (int i = 0; i < images.size(); ++i)
        text.replace(QString("\x01%1\x02").arg(i), images.at(i));
    return text.trimmed();
}

using MediaPaths = QHash<QString, QString>;

// Fold the keys once per import so each field can match them with a hash
// lookup instead of a scan per media entry.
MediaPaths foldMediaKeys(const MediaPaths &media) {
    MediaPaths folded;
    for (auto it = media.constBegin(); it != media.constEnd(); ++it)
        folded.insert(it.key().toCaseFolded(), it.value());
    return folded;
}

QString rewriteAnkiMedia(const QString &html, const MediaPaths &folded) {
    static const QRegularExpression expression(R"re(src=(["'])([^"']+)\1)re",
                                               QRegularExpression::CaseInsensitiveOption);
    return replaceRegex(html, expression, [&](const QRegularExpressionMatch &match) {
        const auto found = folded.constFind(match.captured(2).toCaseFolded());
        if (found == folded.constEnd())
            return match.captured();
        return QStringLiteral("src=%1%2%1").arg(match.captured(1), found.value());
    });
}

// Modern Anki collections declare their field names with COLLATE unicase.
// Qt's SQLite driver does not register that collation, so reading `fields` or
// `templates` fails with "no query solution". The driver handle is the real
// sqlite3 connection; register the collation through the same library Qt
// loaded, without adding a direct sqlite link to the app.
struct sqlite3;

int compareUnicase(void *, int, const void *left, int leftSize, const void *right, int rightSize) {
    const QString a = QString::fromUtf8(static_cast<const char *>(left), leftSize);
    const QString b = QString::fromUtf8(static_cast<const char *>(right), rightSize);
    const int compared = QString::compare(a, b, Qt::CaseInsensitive);
    return compared < 0 ? -1 : compared > 0 ? 1 : 0;
}

void registerUnicaseCollation(QSqlDatabase &db) {
    const QVariant handle = db.driver()->handle();
    if (!handle.isValid() || qstrcmp(handle.typeName(), "sqlite3*") != 0)
        return;
    auto **sqlite = static_cast<sqlite3 **>(const_cast<void *>(handle.constData()));
    if (!sqlite || !*sqlite)
        return;
    static QLibrary library(QStringLiteral("sqlite3"));
    using CreateCollation =
        int (*)(sqlite3 *, const char *, int, void *, int (*)(void *, int, const void *, int, const void *, int));
    const auto create = reinterpret_cast<CreateCollation>(library.resolve("sqlite3_create_collation"));
    if (create)
        create(*sqlite, "unicase", 1, nullptr, compareUnicase);
}

struct NoteTypeInfo {
    QStringList fields;
    QStringList questionFields;
    QStringList answerFields;
    bool cloze = false;
};

// Returns the note-type fields referenced by a card template, in first-use
// order. Anki templates also mention FrontSide, Tags and section markers; the
// field-name filter drops those and keeps only fields this note type has.
QStringList fieldReferences(const QString &format, const QStringList &fields) {
    QHash<QString, QString> canonical;
    for (const QString &field : fields)
        canonical.insert(field.toCaseFolded(), field);
    static const QRegularExpression reference(
        R"re(\{\{\s*[#/^]?\s*(?:(?:cloze|furigana|type|text):)?\s*([^{}]+?)\s*\}\})re");
    QStringList result;
    QSet<QString> seen;
    auto matches = reference.globalMatch(format);
    while (matches.hasNext()) {
        const QString name = canonical.value(matches.next().captured(1).trimmed().toCaseFolded());
        if (name.isEmpty() || seen.contains(name))
            continue;
        seen.insert(name);
        result << name;
    }
    return result;
}

quint64 readVarint(const QByteArray &data, qsizetype *index) {
    quint64 value = 0;
    int shift = 0;
    while (*index < data.size() && shift < 64) {
        const auto byte = static_cast<unsigned char>(data.at((*index)++));
        value |= quint64(byte & 0x7f) << shift;
        if (!(byte & 0x80))
            break;
        shift += 7;
    }
    return value;
}

// Anki's templates.config is a protobuf with the question format in field 1
// and the answer format in field 2. Only those two strings are needed.
QPair<QString, QString> modernTemplateFormats(const QByteArray &config) {
    QString question;
    QString answer;
    qsizetype index = 0;
    while (index < config.size()) {
        const quint64 tag = readVarint(config, &index);
        const int field = int(tag >> 3);
        const int wire = int(tag & 7);
        if (wire == 0) {
            readVarint(config, &index);
        } else if (wire == 1) {
            index += 8;
        } else if (wire == 2) {
            const quint64 length = readVarint(config, &index);
            if (length > quint64(config.size() - index))
                break;
            const QByteArray value = config.mid(index, qsizetype(length));
            if (field == 1)
                question = QString::fromUtf8(value);
            else if (field == 2)
                answer = QString::fromUtf8(value);
            index += qsizetype(length);
        } else if (wire == 5) {
            index += 4;
        } else {
            break;
        }
    }
    return {question, answer};
}

QHash<qint64, NoteTypeInfo> loadNoteTypes(QSqlDatabase &db) {
    QHash<qint64, NoteTypeInfo> types;
    const auto add = [&types](qint64 id, const QStringList &fields, const QString &questionFormat,
                              const QString &answerFormat, bool cloze) {
        NoteTypeInfo info;
        info.fields = fields;
        info.cloze = cloze;
        info.questionFields = fieldReferences(questionFormat, fields);
        if (info.questionFields.isEmpty() && !fields.isEmpty())
            info.questionFields << fields.first();
        const QStringList answerFields = fieldReferences(answerFormat, fields);
        for (const QString &field : answerFields) {
            if (!info.questionFields.contains(field))
                info.answerFields << field;
        }
        if (info.answerFields.isEmpty() && !cloze) {
            for (int i = 1; i < fields.size(); ++i) {
                if (!info.questionFields.contains(fields.at(i)))
                    info.answerFields << fields.at(i);
            }
        }
        types.insert(id, info);
    };

    // Old collections keep their note types as JSON in col.models.
    QSqlQuery models(db);
    if (models.exec(QStringLiteral("SELECT models FROM col")) && models.next()) {
        const QJsonObject object = QJsonDocument::fromJson(models.value(0).toString().toUtf8()).object();
        for (auto it = object.constBegin(); it != object.constEnd(); ++it) {
            const QJsonObject model = it.value().toObject();
            QStringList fields;
            for (const QJsonValue &field : model.value(QStringLiteral("flds")).toArray())
                fields << field.toObject().value(QStringLiteral("name")).toString();
            const QJsonArray templates = model.value(QStringLiteral("tmpls")).toArray();
            const QJsonObject first = templates.isEmpty() ? QJsonObject() : templates.first().toObject();
            add(it.key().toLongLong(), fields, first.value(QStringLiteral("qfmt")).toString(),
                first.value(QStringLiteral("afmt")).toString(), model.value(QStringLiteral("type")).toInt() == 1);
        }
    }

    // Tiny fixtures and a few tools keep just a models(id, type) table. It
    // carries cloze detection even when field names and templates are absent.
    if (types.isEmpty()) {
        QSqlQuery legacy(db);
        if (legacy.exec(QStringLiteral("SELECT id, type FROM models"))) {
            while (legacy.next()) {
                NoteTypeInfo info;
                info.cloze = legacy.value(1).toInt() == 1;
                types.insert(legacy.value(0).toLongLong(), info);
            }
        }
    }

    // Modern collections split note types into notetypes/fields/templates.
    if (types.isEmpty()) {
        QSqlQuery noteTypes(db);
        if (noteTypes.exec(QStringLiteral("SELECT id FROM notetypes"))) {
            while (noteTypes.next()) {
                const qint64 id = noteTypes.value(0).toLongLong();
                QStringList fields;
                QSqlQuery fieldQuery(db);
                fieldQuery.prepare(QStringLiteral("SELECT name FROM fields WHERE ntid = ? ORDER BY ord"));
                fieldQuery.addBindValue(id);
                if (fieldQuery.exec()) {
                    while (fieldQuery.next())
                        fields << fieldQuery.value(0).toString();
                }
                QString questionFormat;
                QString answerFormat;
                QSqlQuery templateQuery(db);
                templateQuery.prepare(
                    QStringLiteral("SELECT config FROM templates WHERE ntid = ? ORDER BY ord LIMIT 1"));
                templateQuery.addBindValue(id);
                if (templateQuery.exec() && templateQuery.next()) {
                    const auto formats = modernTemplateFormats(templateQuery.value(0).toByteArray());
                    questionFormat = formats.first;
                    answerFormat = formats.second;
                }
                add(id, fields, questionFormat, answerFormat,
                    questionFormat.contains(QStringLiteral("{{cloze:"), Qt::CaseInsensitive));
            }
        }
    }
    return types;
}

QByteArray decompressBytes(const QByteArray &input, const QString &program, bool *ok) {
    QProcess process;
    process.start(program, {QStringLiteral("-dc")});
    process.write(input);
    process.closeWriteChannel();
    if (!process.waitForFinished(30000) || process.exitCode() != 0) {
        *ok = false;
        return {};
    }
    *ok = true;
    return process.readAllStandardOutput();
}

// Media manifests changed twice. Old packages store JSON keyed by the numeric
// member name. Modern packages zstd-compress a protobuf whose repeated field 1
// entries are ordered exactly like the numeric members 0, 1, 2, ... and carry
// the real filename in subfield 1.
QVector<QPair<QString, QString>> mediaEntries(const QString &extracted, QString *error) {
    QVector<QPair<QString, QString>> entries;
    QFile mapping(QDir(extracted).filePath(QStringLiteral("media")));
    if (!mapping.open(QIODevice::ReadOnly))
        return entries; // packages without media are common
    QByteArray manifest = mapping.readAll();
    if (manifest.startsWith(QByteArray("\x28\xB5\x2F\xFD", 4))) {
        const QString zstd = QStandardPaths::findExecutable(QStringLiteral("zstd"));
        bool ok = false;
        if (!zstd.isEmpty())
            manifest = decompressBytes(manifest, zstd, &ok);
        if (!ok) {
            if (error)
                *error = tr("Importing this .apkg's media needs the zstd command");
            return entries;
        }
    }
    const QByteArray trimmed = manifest.trimmed();
    if (trimmed.startsWith('{')) {
        const QJsonObject object = QJsonDocument::fromJson(trimmed).object();
        for (auto it = object.constBegin(); it != object.constEnd(); ++it)
            entries << qMakePair(it.key(), it.value().toString());
        return entries;
    }

    qsizetype index = 0;
    int number = 0;
    while (index < manifest.size()) {
        const quint64 tag = readVarint(manifest, &index);
        const int field = int(tag >> 3);
        const int wire = int(tag & 7);
        if (wire != 2) {
            if (wire == 0)
                readVarint(manifest, &index);
            else if (wire == 1)
                index += 8;
            else if (wire == 5)
                index += 4;
            else
                break;
            continue;
        }
        const quint64 length = readVarint(manifest, &index);
        if (length > quint64(manifest.size() - index))
            break;
        const QByteArray message = manifest.mid(index, qsizetype(length));
        index += qsizetype(length);
        if (field != 1)
            continue;
        qsizetype nested = 0;
        QString name;
        while (nested < message.size()) {
            const quint64 nestedTag = readVarint(message, &nested);
            const int nestedField = int(nestedTag >> 3);
            const int nestedWire = int(nestedTag & 7);
            if (nestedWire == 2) {
                const quint64 nestedLength = readVarint(message, &nested);
                if (nestedLength > quint64(message.size() - nested))
                    break;
                if (nestedField == 1)
                    name = QString::fromUtf8(message.mid(nested, qsizetype(nestedLength)));
                nested += qsizetype(nestedLength);
            } else if (nestedWire == 0) {
                readVarint(message, &nested);
            } else {
                break;
            }
        }
        entries << qMakePair(QString::number(number++), name);
    }
    return entries;
}

MediaPaths apkgMedia(const QString &extracted, const QString &directory, QString *error) {
    MediaPaths media;
    const auto entries = mediaEntries(extracted, error);
    if (entries.isEmpty())
        return media;
    const QDir target(directory);
    if (!target.mkpath(QStringLiteral(".")))
        return media;
    const QString zstd = QStandardPaths::findExecutable(QStringLiteral("zstd"));
    for (const auto &entry : entries) {
        const QString name = QFileInfo(entry.second).fileName();
        if (name.isEmpty() || name == QStringLiteral(".") || name == QStringLiteral(".."))
            continue;
        const QString source = QDir(extracted).filePath(QFileInfo(entry.first).fileName());
        const QString destination = target.filePath(name);
        QFile input(source);
        if (!input.open(QIODevice::ReadOnly)) {
            if (error)
                *error = tr("Could not extract media %1").arg(name);
            continue;
        }
        QByteArray bytes = input.readAll();
        if (bytes.startsWith(QByteArray("\x28\xB5\x2F\xFD", 4))) {
            bool ok = false;
            if (!zstd.isEmpty())
                bytes = decompressBytes(bytes, zstd, &ok);
            if (!ok) {
                if (error)
                    *error = tr("Importing this .apkg's media needs the zstd command");
                continue;
            }
        }
        QFile::remove(destination);
        QFile output(destination);
        if (!output.open(QIODevice::WriteOnly) || output.write(bytes) != bytes.size()) {
            QFile::remove(destination);
            if (error)
                *error = tr("Could not extract media %1").arg(name);
            continue;
        }
        output.close();
        const QString url = QUrl::fromLocalFile(destination).toString();
        media.insert(name, url);
        // Old manifests key media by the numeric archive member; fields use
        // the filename, so both keys must resolve.
        media.insert(entry.first, url);
    }
    return media;
}

} // namespace

namespace DeckImport {

bool csv(const QString &path, const QString &deckName, Result *result, QString *error) {
    if (!result)
        return false;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        if (error)
            *error = tr("Cannot read: %1").arg(path);
        return false;
    }
    const QChar delimiter = path.endsWith(".tsv", Qt::CaseInsensitive) ? '\t' : ',';
    QStringList rows = splitRecords(QString::fromUtf8(file.readAll()));
    if (rows.isEmpty()) {
        if (error)
            *error = tr("No rows in %1").arg(path);
        return false;
    }
    const auto first = splitDelimited(rows.first(), delimiter);
    // "front" is an external Anki CSV header alias; keep accepting it.
    const bool hasHeader = !first.isEmpty() && (first.first().contains("question", Qt::CaseInsensitive) ||
                                                first.first().contains("front", Qt::CaseInsensitive));
    if (hasHeader)
        rows.removeFirst();

    result->deckName = deckName.isEmpty() ? QFileInfo(path).completeBaseName() : deckName;
    int rowNumber = 0;
    auto skipRow = [&](const QString &reason) {
        ++result->skipped;
        if (result->problems.size() < 5)
            result->problems << reason;
    };
    for (const QString &row : rows) {
        ++rowNumber;
        const QStringList cells = splitDelimited(row, delimiter);
        if (cells.size() < 2) {
            skipRow(tr("Row %1: needs question and answer").arg(rowNumber));
            continue;
        }
        const QString question = cells.at(0).trimmed();
        const QString answer = cells.at(1).trimmed();
        if (question.isEmpty() || answer.isEmpty()) {
            skipRow(tr("Row %1: empty question or answer").arg(rowNumber));
            continue;
        }
        CardDraft draft;
        draft.question = question;
        draft.answer = answer;
        draft.tags = cells.size() > 2 ? splitDelimited(cells.at(2), ',') : QStringList();
        result->cards << draft;
    }
    return true;
}

bool apkg(const QString &path, const QString &deckName, const QString &decksDir, Result *result, QString *error) {
    if (!result)
        return false;
    QTemporaryDir temp;
    if (!temp.isValid()) {
        if (error)
            *error = tr("Cannot create a temporary directory");
        return false;
    }
    const auto unzip = QStandardPaths::findExecutable("unzip");
    if (unzip.isEmpty()) {
        if (error)
            *error = tr("Importing .apkg needs the unzip command");
        return false;
    }

    // The collection and the media members share one unzip run. Anki stores
    // them flat, so -j gives the temporary directory a predictable layout.
    QProcess archive;
    archive.start(unzip, {QStringLiteral("-o"), QStringLiteral("-j"), QStringLiteral("-d"), temp.path(), path});
    if (!archive.waitForFinished(30000) || archive.exitCode() != 0) {
        if (error)
            *error = tr("Not a readable Anki package: %1").arg(path);
        return false;
    }
    const QDir extracted(temp.path());
    // Every package carries a tiny placeholder collection.anki2 for old Anki
    // versions; the real collection is anki21b (zstd) or anki21 (SQLite or
    // zstd). Prefer the newest member that actually opens, never the placeholder.
    QString database;
    QString decompressionError;
    const QStringList candidates{QStringLiteral("collection.anki21b"), QStringLiteral("collection.anki21"),
                                 QStringLiteral("collection.anki2")};
    const bool hasRealCollection =
        QFile::exists(extracted.filePath(candidates.at(0))) || QFile::exists(extracted.filePath(candidates.at(1)));
    for (const QString &candidate : candidates) {
        // collection.anki2 is the compatibility placeholder when a newer
        // member exists. Importing it would silently import one empty note.
        if (hasRealCollection && candidate == QStringLiteral("collection.anki2"))
            continue;
        const QString collection = extracted.filePath(candidate);
        QFile probe(collection);
        if (!probe.open(QIODevice::ReadOnly))
            continue;
        const QByteArray magic = probe.read(16);
        probe.close();
        if (magic == QByteArray("SQLite format 3\0", 16)) {
            database = collection;
            break;
        }
        const bool zstd = magic.startsWith(QByteArray("\x28\xB5\x2F\xFD", 4));
        const bool gzip = magic.startsWith(QByteArray("\x1F\x8B", 2));
        if (!zstd && !gzip)
            continue;
        const QString tool = QStandardPaths::findExecutable(zstd ? QStringLiteral("zstd") : QStringLiteral("gzip"));
        if (tool.isEmpty()) {
            decompressionError = zstd ? tr("Importing this .apkg needs the zstd command")
                                      : tr("Importing this .apkg needs the gzip command");
            continue;
        }
        const QString decompressed = extracted.filePath("collection-" + candidate + ".db");
        QFile input(collection);
        QProcess unpack;
        unpack.setStandardOutputFile(decompressed);
        unpack.start(tool, {QStringLiteral("-dc")});
        if (input.open(QIODevice::ReadOnly))
            unpack.write(input.readAll());
        unpack.closeWriteChannel();
        if (unpack.waitForFinished(30000) && unpack.exitCode() == 0 && QFile::exists(decompressed)) {
            database = decompressed;
            break;
        }
        QFile::remove(decompressed);
        decompressionError = tr("Could not decompress %1").arg(candidate);
    }
    if (database.isEmpty()) {
        if (error)
            *error =
                decompressionError.isEmpty() ? tr("Not a readable Anki package: %1").arg(path) : decompressionError;
        return false;
    }

    const QString connection = "omacards-apkg-" + QString::number(QRandomGenerator::global()->generate());
    QSqlDatabase db = QSqlDatabase::addDatabase("QSQLITE", connection);
    db.setDatabaseName(database);
    QSqlQuery query;
    // Every exit path must release the named connection; leaks accumulate
    // across imports and keep the temporary database file alive.
    auto closeCollection = [&] {
        query.finish();
        query.clear();
        db.close();
        db = QSqlDatabase();
        QSqlDatabase::removeDatabase(connection);
    };
    if (!db.open()) {
        if (error)
            *error = tr("Cannot read the Anki collection");
        closeCollection();
        return false;
    }
    // Modern field/template tables use Anki's COLLATE unicase. Register it so
    // the metadata queries below can read name and config columns.
    registerUnicaseCollation(db);
    const QHash<qint64, NoteTypeInfo> noteTypes = loadNoteTypes(db);
    query = QSqlQuery(db);
    if (!query.exec("SELECT flds, tags, mid FROM notes") && !query.exec("SELECT flds, tags, 0 FROM notes")) {
        if (error)
            *error = tr("The Anki collection has no notes table");
        closeCollection();
        return false;
    }

    result->deckName = deckName.isEmpty() ? QFileInfo(path).completeBaseName() : deckName;
    const MediaPaths media =
        apkgMedia(temp.path(), decksDir + "/media/" + DeckIO::safeFileName(result->deckName), error);
    const MediaPaths folded = foldMediaKeys(media);
    while (query.next()) {
        const QStringList fields = query.value(0).toString().split(QChar(0x1f));
        if (fields.isEmpty())
            continue;
        const NoteTypeInfo info = noteTypes.value(query.value(2).toLongLong());
        bool cloze = info.cloze;
        QString question;
        QString answer;
        if (info.fields.isEmpty()) {
            // Collections without model metadata keep the old first-two-fields
            // contract; this is also the shape of the tiny test fixtures.
            question = stripHtml(fields.value(0));
            answer = stripHtml(fields.value(1));
        } else {
            const auto value = [&](const QString &name) {
                const int index = info.fields.indexOf(name);
                return index >= 0 && index < fields.size() ? fields.at(index) : QString();
            };
            QStringList questionParts;
            for (const QString &field : info.questionFields) {
                const QString text = value(field);
                if (!text.trimmed().isEmpty())
                    questionParts << text;
            }
            QStringList answerParts;
            for (const QString &field : info.answerFields) {
                const QString text = value(field);
                if (!text.trimmed().isEmpty())
                    answerParts << text;
            }
            question = stripHtml(questionParts.join(QStringLiteral("<br>")));
            answer = cloze ? QString() : stripHtml(answerParts.join(QStringLiteral("<br>")));
        }
        // The Deck parser owns the marker scan: it keeps balanced payload
        // braces (\frac{a}{b}) and drops the Anki ::hint in one pass.
        if (cloze)
            question = DeckIO::normalizeClozeMarkers(question);
        question = rewriteAnkiMedia(question, folded);
        answer = rewriteAnkiMedia(answer, folded);
        if (question.isEmpty() || (!cloze && answer.isEmpty())) {
            ++result->skipped;
            if (result->problems.size() < 5) {
                result->problems << (question.isEmpty() ? tr("Skipped a note with an empty question")
                                                        : tr("Skipped a note with an empty answer"));
            }
            continue;
        }
        if (cloze && !DeckIO::hasClozeMarker(question)) {
            // A Cloze note with no marker has nothing to reveal. Skip it with a
            // problem line so one bad note cannot block the rest of the import.
            ++result->skipped;
            if (result->problems.size() < 5)
                result->problems << tr("Skipped a Cloze note with no {{c1::...}} marker");
            continue;
        }
        CardDraft draft;
        draft.question = question;
        draft.answer = answer;
        draft.type = cloze ? QStringLiteral("cloze") : QStringLiteral("basic");
        draft.tags = query.value(1).toString().simplified().split(' ', Qt::SkipEmptyParts);
        result->cards << draft;
    }
    closeCollection();
    return true;
}

bool file(const QString &path, const QString &deckName, const QString &decksDir, Result *result, QString *error) {
    const QString lower = path.toLower();
    if (lower.endsWith(".apkg"))
        return apkg(path, deckName, decksDir, result, error);
    if (lower.endsWith(".csv") || lower.endsWith(".tsv") || lower.endsWith(".txt"))
        return csv(path, deckName, result, error);
    if (error)
        *error = QCoreApplication::translate("DeckImport", "Unsupported import format: %1").arg(path);
    return false;
}

} // namespace DeckImport
