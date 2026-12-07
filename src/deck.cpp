// Deck files are the source of truth: plain text an agent can edit with sed,
// and a sidecar SQLite database holds only scheduling state.
#include "deck.h"
#include "mathrender.h"

#include <QChar>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QCryptographicHash>
#include <QSaveFile>
#include <QRegularExpression>

namespace DeckIO {

static QString fail(QString *error, const QString &message) {
    if (error)
        *error = message;
    return {};
}

template <typename Replacement>
static QString replaceMatches(const QString &text, const QRegularExpression &expression, Replacement replacement) {
    QString out;
    int last = 0;
    auto matches = expression.globalMatch(text);
    while (matches.hasNext()) {
        const auto match = matches.next();
        out += text.mid(last, match.capturedStart() - last) + replacement(match);
        last = match.capturedEnd();
    }
    return out + text.mid(last);
}

static void appendLine(QString &field, const QString &line) {
    if (field.isEmpty())
        field = line;
    else
        field += "\n" + line;
}

// Deck files use exactly two leading spaces to continue a Q:/A: value. Write
// multiline fields that way so load() and lint() see the same structure.
static void appendField(QStringList &out, const QString &key, const QString &value) {
    QString normalized = value;
    normalized.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
    const QStringList lines = normalized.split('\n');
    out << key + QStringLiteral(": ") + lines.first();
    for (int i = 1; i < lines.size(); ++i)
        out << QStringLiteral("  ") + lines.at(i);
}

QString cardId(const Card &card) {
    const QString source = card.deck + "\x1f" + card.question + "\x1f" + card.answer;
    return QString::fromLatin1(QCryptographicHash::hash(source.toUtf8(), QCryptographicHash::Sha1).toHex().left(12));
}

// The one parse used by load() and lintBytes(): callers pass bytes they have
// already read, so a Deck is read and split exactly once per operation.
static Deck parse(const QString &path, const QByteArray &bytes, QString *error) {
    const QStringList lines = QString::fromUtf8(bytes).split('\n');
    Deck deck;
    deck.path = path;
    deck.name = QFileInfo(path).completeBaseName();

    static const QRegularExpression header(R"re(^#\s*(Deck|Description)\s*:\s*(.*)$)re",
                                           QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression keyLine(R"re(^(Q|A|Answer|tags|type|id)\s*:\s*(.*)$)re",
                                            QRegularExpression::CaseInsensitiveOption);

    QStringList block;
    int startLine = 0;
    auto parseBlock = [&](const QStringList &body, int lineNumber) {
        Card card;
        card.deck = deck.name;
        QString currentKey;
        for (int i = 0; i < body.size(); ++i) {
            const QString raw = body.at(i);
            const bool continuation = raw.startsWith(QLatin1String("  ")) && !currentKey.isEmpty();
            if (!continuation && raw.trimmed().isEmpty())
                continue;
            const auto match = keyLine.match(raw);
            if (match.hasMatch()) {
                const QString key = match.captured(1).toLower();
                const QString value = match.captured(2).trimmed();
                if (key == "q") {
                    currentKey = "q";
                    appendLine(card.question, value);
                } else if (key == "a" || key == "answer") {
                    currentKey = "a";
                    appendLine(card.answer, value);
                } else if (key == "tags") {
                    currentKey = "tags";
                    card.tags << value.split(',', Qt::SkipEmptyParts);
                } else if (key == "type") {
                    card.type = Domain::parseCardType(value.toLower());
                    currentKey.clear();
                } else if (key == "id") {
                    card.id = value;
                    card.explicitId = !value.isEmpty();
                    currentKey.clear();
                }
            } else if (continuation) {
                const QString continued = raw.trimmed();
                if (currentKey == "tags") {
                    // Tags continue as a comma-separated line.
                    card.tags << continued.split(',', Qt::SkipEmptyParts);
                } else {
                    appendLine(currentKey == "q" ? card.question : card.answer, continued);
                }
            } else if (!raw.trimmed().startsWith('#')) {
                if (error)
                    *error = QObject::tr("Unexpected line %1 in %2: %3").arg(lineNumber + i).arg(path, raw);
            }
        }
        card.question = card.question.trimmed();
        card.answer = card.answer.trimmed();
        for (QString &tag : card.tags)
            tag = tag.trimmed();
        card.tags.removeAll(QString());
        if (card.question.isEmpty())
            card.question = displayQuestion(card);
        if (card.question.isEmpty()) {
            if (error)
                *error = QObject::tr("Card without a question in %1 near line %2").arg(path).arg(lineNumber);
            return;
        }
        if (card.id.isEmpty())
            card.id = cardId(card);
        deck.cards << card;
    };

    bool inHeader = true;
    for (int i = 0; i < lines.size(); ++i) {
        const QString raw = lines.at(i);
        // Only an unindented --- separates Cards. A continuation line whose
        // text is --- starts with two spaces and belongs to the field above.
        if (raw == QLatin1String("---")) {
            if (!block.isEmpty()) {
                parseBlock(block, startLine);
                block.clear();
            }
            inHeader = false;
            startLine = i + 1;
            continue;
        }
        if (inHeader) {
            const auto match = header.match(raw);
            if (match.hasMatch()) {
                const QString value = match.captured(2).trimmed();
                if (match.captured(1).compare("Deck", Qt::CaseInsensitive) == 0 && !value.isEmpty())
                    deck.name = value;
                else if (match.captured(1).compare("Description", Qt::CaseInsensitive) == 0)
                    deck.description = value;
            }
            continue;
        }
        block << raw;
    }
    if (!block.isEmpty())
        parseBlock(block, startLine);
    return deck;
}

Deck load(const QString &path, QString *error) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
        return fail(error, QObject::tr("Cannot read deck file: %1").arg(path)), Deck{};

    return parse(path, file.readAll(), error);
}

QVector<Deck> loadAll(const QString &directory, QString *error) {
    QVector<Deck> decks;
    const QDir dir(directory);
    if (!dir.exists()) {
        if (error)
            *error = QObject::tr("Deck directory does not exist: %1").arg(directory);
        return decks;
    }
    const auto files = dir.entryList({"*.txt", "*.deck"}, QDir::Files, QDir::Name);
    for (const QString &name : files) {
        QString deckError;
        Deck deck = load(dir.filePath(name), &deckError);
        if (!deckError.isEmpty()) {
            if (error)
                *error = deckError;
            continue;
        }
        decks << deck;
    }
    return decks;
}

// Lints bytes the caller already read. The Deck parse and the line scan both
// work from those bytes, so no file is opened here.
QVector<DeckIssue> lintBytes(const QString &path, const QByteArray &bytes) {
    QVector<DeckIssue> issues;

    static const QRegularExpression keyLine(R"re(^(Q|A|Answer|tags|type|id)\s*:\s*(.*)$)re",
                                            QRegularExpression::CaseInsensitiveOption);
    MathRenderer math;

    QString error;
    const Deck deck = parse(path, bytes, &error);
    const QStringList lines = QString::fromUtf8(bytes).split('\n');
    QHash<QString, QVector<int>> questionLines;

    bool inBlock = false;
    QString currentKey;
    for (int i = 0; i < lines.size(); ++i) {
        const QString raw = lines.at(i);
        const QString trimmed = raw.trimmed();
        if (trimmed.startsWith(QLatin1String("Q: ")))
            questionLines[trimmed].append(i + 1);
        if (!inBlock) {
            if (raw == QLatin1String("---"))
                inBlock = true;
            continue;
        }
        if (raw == QLatin1String("---")) {
            currentKey.clear();
            continue;
        }
        if (trimmed.isEmpty())
            continue;
        if (keyLine.match(raw).hasMatch()) {
            currentKey = keyLine.match(raw).captured(1).toLower();
            continue;
        }
        if (raw.startsWith(QLatin1String("  "))) {
            if (raw.startsWith(QLatin1String("   "))) {
                DeckIssue issue;
                issue.path = path;
                issue.line = i + 1;
                issue.message = QStringLiteral("Continuation line has more than two leading spaces");
                issue.hint = QStringLiteral("Start multiline Q: or A: with exactly two spaces.");
                issues << issue;
            }
            continue;
        }
        if (trimmed.startsWith('#'))
            continue;
        // One leading space is not a continuation for load(): it rejects the
        // line and loadAll() drops the Deck. That is an Error, not a Warning.
        if (raw.startsWith(QLatin1Char(' '))) {
            DeckIssue issue;
            issue.path = path;
            issue.line = i + 1;
            issue.severity = QStringLiteral("error");
            issue.message = QStringLiteral("Continuation line has one leading space");
            issue.hint = QStringLiteral("Start multiline Q: or A: with exactly two spaces.");
            issues << issue;
            continue;
        }
        DeckIssue issue;
        issue.path = path;
        issue.line = i + 1;
        issue.message = QStringLiteral("Unexpected line in deck file");
        issue.hint = QStringLiteral("Use Q:, A:, tags:, type:, id:, or indent with exactly two spaces.");
        issues << issue;
    }

    if (!error.isEmpty() && !error.startsWith(QStringLiteral("Unexpected line"))) {
        DeckIssue issue;
        issue.path = path;
        issue.severity = QStringLiteral("error");
        issue.message = error;
        issue.hint = QStringLiteral("Fix the format above and run omacards check --json again.");
        issues << issue;
    }

    const auto questionLine = [&questionLines](const QString &question, int occurrence) {
        const QString expected = QStringLiteral("Q: ") + question.trimmed();
        return questionLines.value(expected).value(occurrence - 1, 0);
    };

    QHash<QString, int> seenQuestions;
    for (const Card &card : deck.cards) {
        const QString key = card.question.trimmed().toCaseFolded();
        const int occurrence = key.isEmpty() ? 1 : seenQuestions.value(key, 0) + 1;
        if (!key.isEmpty())
            seenQuestions.insert(key, occurrence);
        const int line = questionLine(card.question, occurrence);
        if (occurrence > 1) {
            DeckIssue issue;
            issue.path = path;
            issue.card = card.id;
            issue.line = line;
            issue.message = QStringLiteral("Duplicate question in deck");
            issue.hint = QStringLiteral("Question already used on line %1; make it distinct.")
                             .arg(questionLine(card.question, 1));
            issues << issue;
        }
        // One issue per Card and macro, naming every field it appears in: an
        // unsupported \foo in both Q and A is one problem, not two.
        QStringList mathOrder;
        QHash<QString, QStringList> mathFields;
        const auto collectMathWarnings = [&](const QString &field, const QString &text) {
            for (const QString &message : math.warnings(text)) {
                if (!mathFields.contains(message))
                    mathOrder << message;
                QStringList &fields = mathFields[message];
                if (!fields.contains(field))
                    fields << field;
            }
        };
        collectMathWarnings(QStringLiteral("question"), card.question);
        collectMathWarnings(QStringLiteral("answer"), card.answer);
        for (const QString &message : mathOrder) {
            DeckIssue issue;
            issue.path = path;
            issue.card = card.id;
            issue.line = line;
            issue.message =
                QStringLiteral("Math warning in %1: %2").arg(mathFields.value(message).join(" and "), message);
            issue.hint = QStringLiteral("Use supported macros, or install tectonic for LaTeX rendering.");
            issues << issue;
        }
        // A Cloze card with no blank has nothing to reveal, so it is an Error
        // and the import or write that would create it fails right away.
        if (card.type.kind == CardType::Cloze && !hasClozeMarker(card.question)) {
            DeckIssue issue;
            issue.path = path;
            issue.card = card.id;
            issue.line = line;
            issue.severity = QStringLiteral("error");
            const int column = clozeProblemColumn(card.question);
            if (column > 0) {
                issue.message = QStringLiteral("Cloze marker has an unbalanced brace at column %1").arg(column);
                issue.hint = QStringLiteral("Balance every { inside the answer, e.g. {{c1::\\(\\frac{a}{b}\\)}}.");
            } else {
                issue.message = QStringLiteral("Cloze card has no marker");
                issue.hint = QStringLiteral("Write a marker like {{c1::answer}} in Q, or change the card type.");
            }
            issues << issue;
        }
    }
    return issues;
}

QVector<DeckIssue> lintFile(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        QVector<DeckIssue> issues;
        DeckIssue issue;
        issue.path = path;
        issue.severity = QStringLiteral("error");
        issue.message = QStringLiteral("Cannot read deck file");
        issue.hint = QStringLiteral("Check file permissions.");
        issues << issue;
        return issues;
    }
    return lintBytes(path, file.readAll());
}

QVector<DeckIssue> lint(const QString &directory) {
    QVector<DeckIssue> issues;
    const QDir dir(directory);
    if (!dir.exists())
        return issues;

    const QStringList files = dir.entryList({"*.txt", "*.deck"}, QDir::Files, QDir::Name);
    for (const QString &name : files)
        issues << lintFile(dir.filePath(name));
    return issues;
}

QString serialize(const Deck &deck) {
    QStringList out;
    out << "# Deck: " + deck.name;
    if (!deck.description.isEmpty())
        out << "# Description: " + deck.description;
    for (const Card &card : deck.cards) {
        out << "---";
        appendField(out, QStringLiteral("Q"), card.question);
        appendField(out, QStringLiteral("A"), card.answer);
        const QString typeText = Domain::toString(card.type);
        if (typeText != QLatin1String("basic"))
            out << "type: " + typeText;
        if (!card.tags.isEmpty())
            out << "tags: " + card.tags.join(", ");
        // Only write the id when it pins the card; hashes stay implicit so the
        // file keeps reading like plain notes.
        if (card.explicitId || (!card.id.isEmpty() && card.id != cardId(card)))
            out << "id: " + card.id;
    }
    return out.join('\n') + "\n";
}

bool save(const Deck &deck, QString *error) {
    return save(deck, nullptr, error);
}

bool save(const Deck &deck, QByteArray *written, QString *error) {
    if (deck.path.isEmpty()) {
        if (error)
            *error = QObject::tr("Deck %1 has no file path").arg(deck.name);
        return false;
    }
    const QByteArray bytes = serialize(deck).toUtf8();
    QSaveFile file(deck.path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        if (error)
            *error = QObject::tr("Cannot write deck file: %1").arg(deck.path);
        return false;
    }
    file.write(bytes);
    if (!file.commit()) {
        if (error)
            *error = QObject::tr("Cannot save deck file: %1").arg(deck.path);
        return false;
    }
    if (written)
        *written = bytes;
    return true;
}

namespace {
// A marker is {{cN::answer}} with an optional second :: segment for a hint.
// The answer may hold balanced braces: LaTeX groups such as \frac{a}{b} and
// ^{n-1} are ordinary Cloze answers. A regular expression cannot bound that,
// so the scan walks the marker and tracks brace depth. Every consumer shares
// this one scan, so detection, display and lint cannot disagree.
struct ClozeMarker {
    int begin = 0;       // index of the opening "{{"
    int end = 0;         // index one past the closing "}}"
    int answerBegin = 0; // start of the payload
    int answerEnd = 0;   // end of the payload, before any ::hint
};

struct ClozeScan {
    QVector<ClozeMarker> markers;
    int problemOffset = -1; // opening brace of a marker that never closed
};

// True at an opener whose digits and :: have the expected shape; payloadStart
// then points at the first character of the answer.
bool startsCloze(const QString &text, int at, int *payloadStart) {
    if (at + 4 >= text.size() || text.at(at) != QLatin1Char('{') || text.at(at + 1) != QLatin1Char('{'))
        return false;
    if (text.at(at + 2) != QLatin1Char('c'))
        return false;
    int i = at + 3;
    const int digitsStart = i;
    while (i < text.size() && text.at(i).isDigit())
        ++i;
    if (i == digitsStart || i + 1 >= text.size() || text.at(i) != QLatin1Char(':') ||
        text.at(i + 1) != QLatin1Char(':'))
        return false;
    if (payloadStart)
        *payloadStart = i + 2;
    return true;
}

ClozeScan scanCloze(const QString &text) {
    ClozeScan scan;
    int i = 0;
    while (i + 3 < text.size()) {
        int payloadStart = 0;
        if (!startsCloze(text, i, &payloadStart)) {
            ++i;
            continue;
        }
        int depth = 0;
        int answerEnd = -1;
        int end = -1;
        for (int p = payloadStart; p < text.size(); ++p) {
            const QChar ch = text.at(p);
            if (ch == QLatin1Char('\n') || ch == QLatin1Char('\r'))
                break; // a marker never spans a line
            if (ch == QLatin1Char('{')) {
                ++depth;
            } else if (ch == QLatin1Char('}')) {
                if (depth > 0) {
                    --depth;
                } else if (p + 1 < text.size() && text.at(p + 1) == QLatin1Char('}')) {
                    if (answerEnd < 0)
                        answerEnd = p;
                    end = p + 2;
                    break;
                } else {
                    break; // one } cannot close a marker
                }
            } else if (ch == QLatin1Char(':') && depth == 0 && answerEnd < 0 && p + 1 < text.size() &&
                       text.at(p + 1) == QLatin1Char(':')) {
                // The first top-level :: ends the payload; the rest is a hint.
                answerEnd = p;
                ++p;
            }
        }
        if (end < 0) {
            if (scan.problemOffset < 0)
                scan.problemOffset = i;
            // Resume inside the opener so a later marker still parses and one
            // broken marker is reported once.
            i += 2;
            continue;
        }
        ClozeMarker marker;
        marker.begin = i;
        marker.end = end;
        marker.answerBegin = payloadStart;
        marker.answerEnd = answerEnd < 0 ? end - 2 : answerEnd;
        scan.markers << marker;
        i = end;
    }
    return scan;
}
} // namespace

bool hasClozeMarker(const QString &question) {
    return !scanCloze(question).markers.isEmpty();
}

// Cloze cards keep the full sentence in Q and the answer is derived from the
// {{c1::hidden}} markers, so agents can write them by hand. A hidden blank is
// one ellipsis in brackets: the old dotted run showed how long the answer was
// and read as punctuation rather than a gap.
static QString hideCloze(const QString &text) {
    const ClozeScan scan = scanCloze(text);
    if (scan.markers.isEmpty())
        return text;
    QString result;
    int copied = 0;
    for (const ClozeMarker &marker : scan.markers) {
        result += text.mid(copied, marker.begin - copied);
        result += QStringLiteral("[\u2026]");
        copied = marker.end;
    }
    result += text.mid(copied);
    return result;
}

// The Answer of a Cloze card is the text its blanks hide. The Question already
// shows the sentence, so revealing it must not repeat the whole card; several
// markers read as a short list in marker order.
static QString clozeAnswers(const QString &text) {
    QStringList answers;
    for (const ClozeMarker &marker : scanCloze(text).markers)
        answers << text.mid(marker.answerBegin, marker.answerEnd - marker.answerBegin).trimmed();
    return answers.join(QStringLiteral(" \u00B7 "));
}

int clozeProblemColumn(const QString &text) {
    const int offset = scanCloze(text).problemOffset;
    return offset < 0 ? 0 : offset + 1;
}

QString normalizeClozeMarkers(const QString &text) {
    const ClozeScan scan = scanCloze(text);
    if (scan.markers.isEmpty())
        return text;
    QString result;
    int copied = 0;
    for (const ClozeMarker &marker : scan.markers) {
        result += text.mid(copied, marker.begin - copied);
        result += QStringLiteral("{{c1::%1}}")
                      .arg(text.mid(marker.answerBegin, marker.answerEnd - marker.answerBegin).trimmed());
        copied = marker.end;
    }
    result += text.mid(copied);
    return result;
}

QString contentHash(const Card &card) {
    const QString source = card.question + "\x1f" + card.answer + "\x1f" + Domain::toString(card.type);
    return QString::fromLatin1(QCryptographicHash::hash(source.toUtf8(), QCryptographicHash::Sha256).toHex().left(16));
}

QString safeFileName(const QString &name) {
    QString result = name.trimmed();
    result.replace(QRegularExpression(R"re([^\w.-]+)re"), "-");
    result.remove(QRegularExpression(R"re(^-+|-+$)re"));
    return result.isEmpty() ? QStringLiteral("Deck") : result;
}

QString displayQuestion(const Card &card) {
    if (card.type.kind == CardType::Cloze)
        return hideCloze(card.question);
    return card.question;
}

QString displayAnswer(const Card &card) {
    if (card.type.kind == CardType::Cloze)
        return clozeAnswers(card.question);
    return card.answer;
}

} // namespace DeckIO
