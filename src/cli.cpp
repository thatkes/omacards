// Agent-facing commands are deterministic, take --json, and never open a GUI.
// Deck files stay the source of truth; these commands only edit those files
// and the SQLite sidecar.
#include "cli.h"

#include "backend.h"
#include "config.h"
#include "deck.h"
#include "importer.h"
#include "deckidresolver.h"
#include "deckrepository.h"
#include "domain.h"
#include "insessionprogression.h"
#include "mathrender.h"
#include "ratingrecording.h"
#include "store.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QObject>
#include <QStandardPaths>
#include <algorithm>
#include <cstdio>
#include <optional>
#include <unistd.h>

namespace {
struct Options {
    QString command;
    QString deck;
    QString question;
    QString answer;
    QString type = "basic";
    QString tags;
    QString card;
    QString path;
    QString newName;
    QString input;
    QString description;
    QString format = "text";
    QString unknownFlag;
    int rating = 0;
    int steps = 10;
    int newCardAllowance = -1;
    int dayStartHour = -1;
    double retention = -1.0;
    bool json = false;
    bool math = false;
    bool strict = false;
    bool newCardAllowanceSet = false;
    bool dayStartHourSet = false;
    bool retentionSet = false;
    QString argumentError;
    bool deckSet = false;
    bool questionSet = false;
    bool answerSet = false;
    bool typeSet = false;
    bool tagsSet = false;
    bool help = false;
    bool descriptionSet = false;
};

// The one GUI command path. Every other first token is an attempted CLI
// command, including unknown ones, so typos fail fast instead of opening a GUI
// event loop that never returns.
const QString &guiCommand() {
    static const QString command = QStringLiteral("open");
    return command;
}

// Help is a request for syntax, never a positional value or a flag argument.
bool hasHelpFlag(const QStringList &arguments) {
    return arguments.contains(QStringLiteral("--help")) || arguments.contains(QStringLiteral("-h"));
}

// One flag table drives both spellings. Every value flag accepts `--name VALUE`
// and `--name=VALUE`; short aliases stay separate-only. Boolean flags take no
// value, so `--json=...` is an unknown flag. A value that is itself a known
// flag must use the equals form, e.g. `--question=--json`.
const QStringList &valueFlagNames() {
    static const QStringList names = {
        QStringLiteral("deck"),           QStringLiteral("question"),    QStringLiteral("answer"),
        QStringLiteral("type"),           QStringLiteral("tags"),        QStringLiteral("card"),
        QStringLiteral("input"),          QStringLiteral("description"), QStringLiteral("format"),
        QStringLiteral("rating"),         QStringLiteral("steps"),       QStringLiteral("new-card-allowance"),
        QStringLiteral("day-start-hour"), QStringLiteral("retention")};
    return names;
}

const QHash<QString, QString> &valueFlagAliases() {
    static const QHash<QString, QString> aliases = {
        {QStringLiteral("-d"), QStringLiteral("deck")},   {QStringLiteral("-q"), QStringLiteral("question")},
        {QStringLiteral("-a"), QStringLiteral("answer")}, {QStringLiteral("-c"), QStringLiteral("card")},
        {QStringLiteral("-i"), QStringLiteral("input")},  {QStringLiteral("-r"), QStringLiteral("rating")}};
    return aliases;
}

bool isBooleanFlagName(const QString &name) {
    return name == QLatin1String("json") || name == QLatin1String("math") || name == QLatin1String("strict") ||
           name == QLatin1String("help");
}

// True for any token a user could have meant as a flag, in either spelling.
// Lookahead uses this so a known flag is never consumed as another flag's value.
bool isKnownFlagToken(const QString &arg) {
    if (arg.startsWith(QLatin1String("--"))) {
        const QString name = arg.mid(2).section(QLatin1Char('='), 0, 0);
        return valueFlagNames().contains(name) || isBooleanFlagName(name);
    }
    if (arg.size() == 2 && arg.startsWith(QLatin1Char('-')))
        return valueFlagAliases().contains(arg) || arg == QLatin1String("-h");
    return false;
}

QString valueFlagName(const QString &arg) {
    if (arg.startsWith(QLatin1String("--")) && !arg.contains(QLatin1Char('='))) {
        const QString name = arg.mid(2);
        return valueFlagNames().contains(name) ? name : QString();
    }
    if (arg.size() == 2 && arg.startsWith(QLatin1Char('-')))
        return valueFlagAliases().value(arg);
    return {};
}

QString booleanFlagName(const QString &arg) {
    if (arg.startsWith(QLatin1String("--")) && !arg.contains(QLatin1Char('='))) {
        const QString name = arg.mid(2);
        return isBooleanFlagName(name) ? name : QString();
    }
    if (arg == QLatin1String("-h"))
        return QStringLiteral("help");
    return {};
}

void assignFlagValue(Options &options, const QString &name, const QString &value) {
    auto setError = [&](const QString &message) {
        if (options.argumentError.isEmpty())
            options.argumentError = message;
    };
    if (name == QLatin1String("deck")) {
        options.deck = value;
        options.deckSet = true;
    } else if (name == QLatin1String("question")) {
        options.question = value;
        options.questionSet = true;
    } else if (name == QLatin1String("answer")) {
        options.answer = value;
        options.answerSet = true;
    } else if (name == QLatin1String("type")) {
        options.type = value;
        options.typeSet = true;
    } else if (name == QLatin1String("tags")) {
        options.tags = value;
        options.tagsSet = true;
    } else if (name == QLatin1String("card")) {
        options.card = value;
    } else if (name == QLatin1String("input")) {
        options.input = value;
    } else if (name == QLatin1String("description")) {
        options.description = value;
        options.descriptionSet = true;
    } else if (name == QLatin1String("format")) {
        options.format = value;
    } else if (name == QLatin1String("rating")) {
        options.rating = value.toInt();
    } else if (name == QLatin1String("steps")) {
        options.steps = value.toInt();
    } else if (name == QLatin1String("new-card-allowance")) {
        bool ok = false;
        options.newCardAllowance = value.toInt(&ok);
        options.newCardAllowanceSet = true;
        if (!ok)
            setError(QObject::tr("--new-card-allowance must be a number"));
    } else if (name == QLatin1String("day-start-hour")) {
        bool ok = false;
        options.dayStartHour = value.toInt(&ok);
        options.dayStartHourSet = true;
        if (!ok)
            setError(QObject::tr("--day-start-hour must be a number"));
    } else if (name == QLatin1String("retention")) {
        bool ok = false;
        options.retention = value.toDouble(&ok);
        options.retentionSet = true;
        if (!ok)
            setError(QObject::tr("--retention must be a number"));
    }
}

// Frozen wrapper text lives beside the registry in src/cli-wrappers.txt and is
// embedded as a Qt resource, so the implementation and the pinned assertions
// read one source. Keys are `name=text`; `%1` is the Store error placeholder.
QHash<QString, QString> readCliWrappers() {
    QHash<QString, QString> wrappers;
    QFile file(QStringLiteral(":/cli-wrappers.txt"));
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
        return wrappers;
    while (!file.atEnd()) {
        const QString line = QString::fromUtf8(file.readLine()).trimmed();
        if (line.isEmpty() || line.startsWith(QLatin1Char('#')))
            continue;
        const int separator = line.indexOf(QLatin1Char('='));
        if (separator > 0)
            wrappers.insert(line.left(separator), line.mid(separator + 1));
    }
    return wrappers;
}

// The registry is a plain text file embedded as a Qt resource. Reading it (not
// a compiled constant) lets tooling inspect the same command paths before the
// app is built.
QStringList readCommandPaths() {
    QStringList paths;
    QFile registry(QStringLiteral(":/command-paths.txt"));
    if (!registry.open(QIODevice::ReadOnly | QIODevice::Text))
        return paths;
    while (!registry.atEnd()) {
        const QString line = QString::fromUtf8(registry.readLine()).trimmed();
        if (!line.isEmpty() && !line.startsWith(QLatin1Char('#')))
            paths << line;
    }
    return paths;
}

QString commandToken(const QString &path) {
    return path.section(QLatin1Char(' '), 0, 0);
}

bool isHeadlessCommand(const QString &command) {
    return Cli::headlessCommands().contains(command);
}

QString clozeMarkerRequiredMessage() {
    return QObject::tr("Use a cloze marker like {{c1::answer}} in the question");
}

Options parse(const QStringList &arguments) {
    Options options;
    for (int i = 0; i < arguments.size(); ++i) {
        const QString arg = arguments.at(i);
        if (arg.startsWith(QLatin1String("--")) && arg.contains(QLatin1Char('='))) {
            const int separator = arg.indexOf(QLatin1Char('='));
            const QString name = arg.mid(2, separator - 2);
            if (valueFlagNames().contains(name))
                assignFlagValue(options, name, arg.mid(separator + 1));
            else if (options.unknownFlag.isEmpty())
                options.unknownFlag = arg;
            continue;
        }
        const QString booleanName = booleanFlagName(arg);
        if (!booleanName.isEmpty()) {
            if (booleanName == QLatin1String("json"))
                options.json = true;
            else if (booleanName == QLatin1String("math"))
                options.math = true;
            else if (booleanName == QLatin1String("strict"))
                options.strict = true;
            else
                options.help = true;
            continue;
        }
        const QString valueName = valueFlagName(arg);
        if (!valueName.isEmpty()) {
            // A known flag after a value flag means the value was omitted, not
            // that the flag itself is the value.
            if (i + 1 >= arguments.size() || isKnownFlagToken(arguments.at(i + 1))) {
                if (options.argumentError.isEmpty())
                    options.argumentError = QObject::tr("Missing value for flag: %1").arg(arg);
                continue;
            }
            assignFlagValue(options, valueName, arguments.at(++i));
            continue;
        }
        if (arg.startsWith(QLatin1String("--"))) {
            if (options.unknownFlag.isEmpty())
                options.unknownFlag = arg;
            continue;
        }
        if (options.command.isEmpty()) {
            options.command = arg;
        } else if (options.command == QLatin1String("rename-deck")) {
            if (options.path.isEmpty())
                options.path = arg;
            else if (options.newName.isEmpty())
                options.newName = arg;
        } else if (options.path.isEmpty()) {
            options.path = arg;
        }
    }
    return options;
}

void write(const QJsonObject &object, bool json, const QString &human) {
    if (json) {
        const QByteArray bytes = QJsonDocument(object).toJson(QJsonDocument::Compact);
        fwrite(bytes.constData(), 1, static_cast<size_t>(bytes.size()), stdout);
        fputc('\n', stdout);
    } else {
        fprintf(stdout, "%s\n", qPrintable(human));
    }
}

int fail(const QString &message, bool json) {
    if (json) {
        QJsonObject object;
        object.insert("ok", false);
        object.insert("error", message);
        write(object, true, {});
    } else {
        fprintf(stderr, "%s\n", qPrintable(message));
    }
    return 1;
}

// HOME is the only input to the install target. The bare `skill` command and
// the `skill status` subcommand share this read-only snapshot.
QString skillTargetPath() {
    return QDir::homePath() + QStringLiteral("/.agents/skills/omacards/SKILL.md");
}

struct SkillStatus {
    QString path;
    bool installed = false;
    bool matches = false;
};

SkillStatus readSkillStatus() {
    SkillStatus status;
    status.path = skillTargetPath();
    status.installed = QFileInfo::exists(status.path);
    if (!status.installed)
        return status;
    QFile bundled(QStringLiteral(":/skill/SKILL.md"));
    const QByteArray source = bundled.open(QIODevice::ReadOnly) ? bundled.readAll() : QByteArray();
    QFile installed(status.path);
    status.matches = installed.open(QIODevice::ReadOnly) && installed.readAll() == source;
    return status;
}

QJsonObject skillStatusJson(const SkillStatus &status) {
    QJsonObject object;
    object.insert("ok", true);
    object.insert("installed", status.installed);
    object.insert("path", status.path);
    object.insert("matches", status.matches);
    return object;
}

QString skillStatusText(const SkillStatus &status) {
    QStringList lines;
    lines << QStringLiteral("Skill installed: %1").arg(status.installed ? QStringLiteral("yes") : QStringLiteral("no"));
    if (status.installed) {
        lines << QStringLiteral("Installed copy matches bundled source: %1")
                     .arg(status.matches ? QStringLiteral("yes") : QStringLiteral("no"));
    }
    lines << QStringLiteral("Skill target: %1").arg(status.path);
    return lines.join(QLatin1Char('\n'));
}

QString skillHelpNotes() {
    return QStringLiteral("Target: %1\n"
                          "Install JSON: `skill install --json` returns `ok`, `installed`, `path` and `changed`.\n"
                          "`changed` is false when the installed copy already matches the bundled source.\n"
                          "Installs are idempotent: an unchanged generated copy is left alone; a changed copy is "
                          "overwritten.\n"
                          "Restart the agent to load a new skill.\n")
        .arg(skillTargetPath());
}

struct DeckIssueReport {
    QJsonArray entries;
    QStringList lines;
    int errors = 0;
    int warnings = 0;
};

void appendDeckIssue(DeckIssueReport *report, const DeckIssue &issue) {
    QJsonObject entry;
    entry.insert("path", issue.path);
    if (!issue.card.isEmpty())
        entry.insert("card", issue.card);
    if (issue.line > 0)
        entry.insert("line", issue.line);
    entry.insert("severity", issue.severity);
    entry.insert("message", issue.message);
    entry.insert("hint", issue.hint);
    report->entries << entry;
    if (issue.severity == QLatin1String("error"))
        ++report->errors;
    else
        ++report->warnings;
    report->lines << QStringLiteral("%1:%2 %3: %4 (%5)")
                         .arg(issue.path)
                         .arg(issue.line)
                         .arg(issue.severity, issue.message, issue.hint);
}

DeckIssueReport deckIssueReport(const QString &decksDirectory, const QString &targetPath) {
    DeckIssueReport report;
    for (const DeckIssue &issue : DeckIO::lint(decksDirectory)) {
        if (!targetPath.isEmpty() && issue.path != targetPath)
            continue;
        appendDeckIssue(&report, issue);
    }
    return report;
}

DeckIssueReport deckIssueReportForFile(const QString &path) {
    DeckIssueReport report;
    for (const DeckIssue &issue : DeckIO::lintFile(path))
        appendDeckIssue(&report, issue);
    return report;
}

QJsonObject issueCountsJson(const DeckIssueReport &report) {
    QJsonObject counts;
    counts.insert("error", report.errors);
    counts.insert("warning", report.warnings);
    return counts;
}

QString deckCommandHint(const QString &command, const QString &deckName) {
    bool needsQuotes = false;
    for (const QChar ch : deckName) {
        if (ch.isSpace()) {
            needsQuotes = true;
            break;
        }
    }
    if (!needsQuotes)
        return QStringLiteral("omacards %1 --deck %2").arg(command, deckName);
    QString escaped = deckName;
    escaped.replace(QLatin1Char('\''), QStringLiteral("'\\''"));
    return QStringLiteral("omacards %1 --deck '%2'").arg(command, escaped);
}

QString checkCommandHint(const QString &deckName) {
    return deckCommandHint(QStringLiteral("check"), deckName);
}

QString missingDeckMessage() {
    return QObject::tr("Name a Deck with --deck NAME (or -d NAME).");
}

QString unknownDeckMessage(const QString &requested) {
    return QObject::tr("No Deck named %1. Run 'omacards decks' to see available Decks.").arg(requested);
}

QString unreadableDeckMessage(const QString &requested, const QString &path) {
    return QObject::tr("Cannot read the Deck file at %1. Run '%2' to see Deck issues.")
        .arg(path, checkCommandHint(requested));
}

QString emptyDeckMessage(const QString &deckName) {
    return QObject::tr("Deck %1 has no Cards. Add a Card to it before using this command.").arg(deckName);
}

int failEmptyDeck(const QString &deckName, const DeckIssueReport &report, bool json,
                  const QString &messageOverride = {}) {
    const QString message = messageOverride.isEmpty() ? emptyDeckMessage(deckName) : messageOverride;
    const QString hint = checkCommandHint(deckName);
    if (json) {
        QJsonObject object;
        object.insert("ok", false);
        object.insert("error", message);
        object.insert("deck", deckName);
        object.insert("issues", report.entries);
        object.insert("issueCounts", issueCountsJson(report));
        object.insert("hint", hint);
        write(object, true, {});
    } else {
        fprintf(stderr, "%s\n", qPrintable(message));
        for (const QString &line : report.lines)
            fprintf(stderr, "%s\n", qPrintable(line));
        fprintf(stderr, "%s\n", qPrintable(hint));
    }
    return 1;
}

QVector<Card> allCards(const QVector<Deck> &decks, const QString &deckName) {
    QVector<Card> cards;
    for (const Deck &deck : decks) {
        if (!deckName.isEmpty() && deck.name != deckName)
            continue;
        cards << deck.cards;
    }
    return cards;
}

QJsonObject cardJson(const Card &card) {
    QJsonObject object;
    object.insert("id", card.id);
    object.insert("deck", card.deck);
    object.insert("question", card.question);
    object.insert("answer", card.answer);
    object.insert("type", Domain::toString(card.type));
    QJsonArray tags;
    for (const QString &tag : card.tags)
        tags << tag;
    object.insert("tags", tags);
    return object;
}

bool readCardInput(const Options &options, QByteArray *bytes, QString *error) {
    const QString source = options.input.isEmpty() ? options.path : options.input;
    if (source.isEmpty() || source == QLatin1String("-")) {
        if (::isatty(fileno(stdin))) {
            if (error)
                *error = QObject::tr("Use --input FILE or pipe JSON to stdin");
            return false;
        }
        char buffer[4096];
        size_t count = 0;
        while ((count = fread(buffer, 1, sizeof(buffer), stdin)) > 0)
            bytes->append(buffer, static_cast<int>(count));
        return true;
    }
    QFile file(source);
    if (!file.open(QIODevice::ReadOnly)) {
        if (error)
            *error = QObject::tr("Cannot read: %1").arg(source);
        return false;
    }
    *bytes = file.readAll();
    return true;
}

bool parseCardDrafts(const QByteArray &data, const QString &descriptionFlag, QVector<CardDraft> *drafts,
                     QString *description, QString *error) {
    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(data, &parseError);
    if (parseError.error != QJsonParseError::NoError) {
        if (error)
            *error = QObject::tr("Invalid JSON: %1").arg(parseError.errorString());
        return false;
    }

    QJsonArray cards;
    *description = descriptionFlag;
    if (document.isArray()) {
        cards = document.array();
    } else if (document.isObject()) {
        const QJsonObject root = document.object();
        cards = root.value(QStringLiteral("cards")).toArray();
        if (descriptionFlag.isEmpty())
            *description = root.value(QStringLiteral("description")).toString();
    } else {
        if (error)
            *error = QObject::tr("Expected a JSON array or an object with a cards array");
        return false;
    }
    if (cards.isEmpty()) {
        if (error)
            *error = QObject::tr("No cards in JSON input");
        return false;
    }

    for (int i = 0; i < cards.size(); ++i) {
        if (!cards.at(i).isObject()) {
            if (error)
                *error = QObject::tr("cards[%1] must be an object").arg(i);
            return false;
        }
        const QJsonObject entry = cards.at(i).toObject();
        CardDraft draft;
        draft.question = entry.value(QStringLiteral("question")).toString();
        draft.answer = entry.value(QStringLiteral("answer")).toString();
        draft.type = entry.value(QStringLiteral("type")).toString(QStringLiteral("basic"));
        const QJsonValue tags = entry.value(QStringLiteral("tags"));
        if (tags.isArray()) {
            for (const QJsonValue &tag : tags.toArray())
                draft.tags << tag.toString();
        } else if (!tags.isUndefined() && !tags.isNull()) {
            draft.tags = tags.toString().split(',', Qt::SkipEmptyParts);
        }
        if (draft.question.trimmed().isEmpty()) {
            if (error)
                *error = QObject::tr("cards[%1] needs a question").arg(i);
            return false;
        }
        if (Domain::cardTypeFromString(draft.type) == CardType::Invalid) {
            if (error)
                *error = QObject::tr("cards[%1] has an invalid type: %2").arg(i).arg(draft.type);
            return false;
        }
        drafts->append(draft);
    }
    return true;
}

QString usage() {
    return QStringLiteral("omacards — keyboard flashcards for Omarchy\n\n"
                          "Usage:\n"
                          "  omacards [open]                  Start the GUI\n"
                          "  omacards check [--deck NAME] [--math] [--strict] [--json]\n"
                          "                                   Show decks, cards, due count, math and issues\n"
                          "  omacards decks [--json]          List decks\n"
                          "  omacards decks current [--json]  Show the Current deck\n"
                          "  omacards use-deck NAME [--json] Choose the Current deck\n"
                          "  omacards validate PATH [--strict] [--json]\n"
                          "                                   Check a deck file without writing it\n"
                          "  omacards cards [--deck D] [--json]\n"
                          "  omacards search TERM [--deck D] [--json]\n"
                          "  omacards preview --deck D [--card ID] [--format text|html|markdown] [--json]\n"
                          "  omacards warm --deck D [--json]          Render a Deck's math SVGs ahead of study\n"
                          "  omacards add-deck NAME [--description TEXT] [--json]\n"
                          "  omacards add-cards --deck NAME [--description TEXT] [--input FILE|-] [--json]\n"
                          "  omacards add-card -q Q -a A [-d D] [--type cloze] [--tags a,b] [--json]\n"
                          "  omacards edit-card -c ID [-q Q] [-a A] [--type T] [--tags a,b] [--json]\n"
                          "  omacards edit-deck NAME --description TEXT [--json]\n"
                          "  omacards delete-card -c ID [-d D] [--json]\n"
                          "  omacards delete-deck NAME [--json]\n"
                          "  omacards rename-deck OLD NEW [--json]\n"
                          "  omacards import PATH [-d D] [--json]\n"
                          "  omacards due [-d D] [--json]\n"
                          "  omacards review -c ID -r 1|3 [--json]\n"
                          "  omacards cram [-d D] [--steps N] [--json]\n"
                          "  omacards stats [--json]\n"
                          "  omacards forecast [--deck D] [--json]\n"
                          "  omacards config [--new-card-allowance N] [--day-start-hour H]\n"
                          "                       [--retention 0.70-0.99] [--json]\n"
                          "  omacards skill install [--json]\n"
                          "  omacards skill status [--json]\n"
                          "\n"
                          "Agent integration: run 'omacards skill install' to install the skill to %1.\n")
        .arg(skillTargetPath());
}

struct CommandHelpText {
    QString purpose;
    QString flags;
    QString example;
};

// Help prose lives beside the registry in src/command-help.txt and is embedded
// as a Qt resource, so lint can read the same wording without building the app.
// Command discovery still comes from commandPaths(); this only supplies text.
QHash<QString, CommandHelpText> readCommandHelpTexts() {
    QHash<QString, CommandHelpText> texts;
    QFile help(QStringLiteral(":/command-help.txt"));
    if (!help.open(QIODevice::ReadOnly | QIODevice::Text))
        return texts;

    QString path;
    CommandHelpText text;
    const auto storeBlock = [&]() {
        if (!path.isEmpty())
            texts.insert(path, text);
        path.clear();
        text = CommandHelpText();
    };
    while (!help.atEnd()) {
        const QString line = QString::fromUtf8(help.readLine()).trimmed();
        if (line.isEmpty()) {
            storeBlock();
            continue;
        }
        if (line.startsWith(QLatin1Char('#')))
            continue;
        const int colon = line.indexOf(QLatin1Char(':'));
        if (colon < 0)
            continue;
        const QString field = line.left(colon);
        const QString value = line.mid(colon + 1).trimmed();
        if (field == QLatin1String("Path"))
            path = value;
        else if (field == QLatin1String("Purpose"))
            text.purpose = value;
        else if (field == QLatin1String("Flags"))
            text.flags = value;
        else if (field == QLatin1String("Example"))
            text.example = value;
    }
    storeBlock();
    return texts;
}

QString commandHelp(const QString &command) {
    if (command.isEmpty() || Cli::isHelpCommand(command.section(QLatin1Char(' '), 0, 0)) ||
        !Cli::commandPaths().contains(command))
        return usage();

    static const QHash<QString, CommandHelpText> texts = readCommandHelpTexts();
    const CommandHelpText text = texts.value(command);
    const QString purpose = text.purpose.isEmpty() ? QObject::tr("Run the %1 command.").arg(command) : text.purpose;
    const QString flags = text.flags.isEmpty() ? QStringLiteral("--help, -h") : text.flags;
    const QString example = text.example.isEmpty() ? QStringLiteral("omacards %1 --help").arg(command) : text.example;
    QString help = QStringLiteral("omacards %1 --help\n\nPurpose: %2\nFlags: %3\nExample: %4\n")
                       .arg(command, purpose, flags, example);
    if (command == QLatin1String("skill") || command == QLatin1String("skill install") ||
        command == QLatin1String("skill status"))
        help += skillHelpNotes();
    return help;
}
} // namespace

namespace Cli {

QStringList commandPaths() {
    static const QStringList paths = readCommandPaths();
    return paths;
}

QStringList headlessCommands() {
    static const QStringList commands = [] {
        QStringList result;
        for (const QString &path : commandPaths()) {
            const QString token = commandToken(path);
            if (token != guiCommand() && !result.contains(token))
                result << token;
        }
        return result;
    }();
    return commands;
}

bool isHelpCommand(const QString &command) {
    static const QStringList helpCommands = [] {
        QStringList result;
        for (const QString &path : commandPaths()) {
            const QString token = commandToken(path);
            const bool isHelp = token == QLatin1String("help") || token.startsWith(QLatin1Char('-'));
            if (isHelp && !result.contains(token))
                result << token;
        }
        return result;
    }();
    return helpCommands.contains(command);
}

bool needsOffscreen(const QStringList &arguments) {
    if (arguments.isEmpty() || arguments.first().isEmpty())
        return false; // no command: start the GUI
    if (hasHelpFlag(arguments))
        return true; // probing syntax must never start the GUI event loop
    return arguments.first() != guiCommand();
}

int run(const QStringList &arguments) {
    const Options options = parse(arguments);
    // Help is answered before positional parsing reaches a command body, so
    // a probe cannot create a Deck, install the skill or run a command.
    if (options.help) {
        const QString key =
            options.path.isEmpty() ? options.command : options.command + QLatin1Char(' ') + options.path;
        fprintf(stdout, "%s", qPrintable(commandHelp(commandPaths().contains(key) ? key : options.command)));
        return 0;
    }
    // `help <command>` answers with the same text as `<command> --help`. The
    // parser keeps only the first positional in options.path, so read the
    // requested path from the arguments to cover two-token paths as well.
    if (options.command == QLatin1String("help") && !options.path.isEmpty()) {
        const int helpIndex = arguments.indexOf(options.command);
        QStringList requested;
        for (const QString &arg : arguments.mid(helpIndex + 1)) {
            if (!arg.startsWith(QLatin1Char('-')))
                requested << arg;
        }
        const QString key = requested.join(QLatin1Char(' '));
        if (Cli::commandPaths().contains(key)) {
            fprintf(stdout, "%s", qPrintable(commandHelp(key)));
            return 0;
        }
    }
    if (options.command.isEmpty() || isHelpCommand(options.command)) {
        fprintf(stdout, "%s", qPrintable(usage()));
        // `help` is the one text-mode entry point that nudges an agent towards
        // the skill. Help flags and JSON probes stay silent so they keep their
        // existing clean contracts.
        if (options.command == QLatin1String("help") && !options.json && !readSkillStatus().installed) {
            const QString nudge =
                QObject::tr("Agent skill not installed; run 'omacards skill install' to install it to %1")
                    .arg(skillTargetPath());
            fprintf(stderr, "%s\n", qPrintable(nudge));
        }
        return 0;
    }
    if (!isHeadlessCommand(options.command))
        return fail(QObject::tr("Unknown command: %1").arg(options.command), options.json);
    if (!options.argumentError.isEmpty())
        return fail(options.argumentError, options.json);
    if (!options.unknownFlag.isEmpty())
        return fail(QObject::tr("Unknown flag: %1").arg(options.unknownFlag), options.json);
    // config changes global Settings only. A Deck scope is meaningless there,
    // so reject the flag before Backend initialization can write anything.
    if (options.command == "config" && options.deckSet)
        return fail(QObject::tr("Unknown flag: %1").arg(QStringLiteral("--deck")), options.json);

    // Bare `skill` and `skill status` are read-only probes: report the shared
    // status snapshot and skip backend initialization so neither the state
    // database nor the skill is written.
    if (options.command == "skill" && (options.path.isEmpty() || options.path == QLatin1String("status"))) {
        const SkillStatus status = readSkillStatus();
        if (options.json) {
            write(skillStatusJson(status), true, {});
        } else if (options.path.isEmpty()) {
            fprintf(stdout, "%s\n\n%s", qPrintable(skillStatusText(status)),
                    qPrintable(commandHelp(QStringLiteral("skill"))));
        } else {
            fprintf(stdout, "%s\n", qPrintable(skillStatusText(status)));
        }
        return 0;
    }

    // A dry run for a Deck file the user is writing or about to import. It runs
    // before Backend exists, so it writes nothing: not the file, the Deck
    // directory or the state database.
    if (options.command == "validate") {
        if (options.path.isEmpty())
            return fail(QObject::tr("Name a deck file: omacards validate PATH"), options.json);
        const QString path = QFileInfo(options.path).absoluteFilePath();
        if (!QFileInfo(path).isFile())
            return fail(QObject::tr("Cannot read deck file: %1").arg(path), options.json);

        const DeckIssueReport report = deckIssueReportForFile(path);
        const Deck deck = DeckIO::load(path);
        const bool strictPassed = !options.strict || report.entries.isEmpty();

        QJsonObject object;
        object.insert("ok", report.errors == 0);
        if (options.strict)
            object.insert("strictPassed", strictPassed);
        object.insert("path", path);
        object.insert("cards", deck.cards.size());
        object.insert("issues", report.entries);
        object.insert("issueCounts", issueCountsJson(report));

        QString human = QObject::tr("%1 · %2 cards · %3 errors · %4 warnings")
                            .arg(QFileInfo(path).fileName())
                            .arg(deck.cards.size())
                            .arg(report.errors)
                            .arg(report.warnings);
        if (!report.lines.isEmpty())
            human += QLatin1String("\n") + report.lines.join(QLatin1String("\n"));
        write(object, options.json, human);
        // Any Error fails the command; --strict also fails on warnings.
        return report.errors == 0 && strictPassed ? 0 : 1;
    }

    auto ownedBackend = Backend::fromEnvironment();
    Backend &backend = *ownedBackend;

    // `warm` reads Deck files only. Skipping initialize() keeps the study
    // session from presenting a card (and queueing its math) in a headless
    // process, and leaves the selected Deck and study order untouched.
    if (options.command == "warm") {
        const bool json = options.json;
        if (options.deck.isEmpty())
            return fail(missingDeckMessage(), json);
        const QVector<Deck> warmDecks = DeckIO::loadAll(backend.decksDirectory());
        const DeckIdResolver::Outcome resolved =
            DeckIdResolver::resolve(warmDecks, backend.decksDirectory(), options.deck);
        QString targetPath;
        QVector<Deck> targets;
        if (resolved.resolved()) {
            for (const Deck &deck : warmDecks) {
                if (deck.name == resolved.deckId())
                    targets << deck;
            }
            targetPath = resolved.deckPath();
        } else if (resolved.fileScoped()) {
            // Keep the file-scoped report and failure keys, but name the read
            // failure instead of claiming the Deck has no Cards.
            return failEmptyDeck(options.deck, deckIssueReportForFile(resolved.deckPath()), json,
                                 unreadableDeckMessage(options.deck, resolved.deckPath()));
        } else {
            return fail(unknownDeckMessage(options.deck), json);
        }
        const QVector<Card> cards = allCards(targets, {});
        if (cards.isEmpty())
            return failEmptyDeck(options.deck, deckIssueReportForFile(targetPath), json);

        MathRenderer renderer;
        int rendered = 0;
        int cached = 0;
        for (const Card &card : cards) {
            int fieldCached = 0;
            rendered += renderer.warm(DeckIO::displayQuestion(card), &fieldCached);
            cached += fieldCached;
            fieldCached = 0;
            rendered += renderer.warm(DeckIO::displayAnswer(card), &fieldCached);
            cached += fieldCached;
        }

        QJsonObject object;
        object.insert("ok", true);
        object.insert("deck", options.deck);
        object.insert("rendered", rendered);
        object.insert("cached", cached);
        const QString human =
            QObject::tr("Warmed %1: %2 rendered · %3 cached").arg(options.deck).arg(rendered).arg(cached);
        write(object, json, human);
        return 0;
    }

    // `preview` reads Deck files only. Like `warm`, it skips initialize() so
    // the study session does not present a card and claim its math renders
    // while this command renders the same expressions for the preview.
    if (options.command == "preview") {
        const bool json = options.json;
        if (options.deck.isEmpty())
            return fail(missingDeckMessage(), json);
        if (options.format != QLatin1String("text") && options.format != QLatin1String("html") &&
            options.format != QLatin1String("markdown"))
            return fail(QObject::tr("--format must be text, html or markdown"), json);
        const QVector<Deck> previewDecks = DeckIO::loadAll(backend.decksDirectory());
        const DeckIdResolver::Outcome resolved =
            DeckIdResolver::resolve(previewDecks, backend.decksDirectory(), options.deck);
        if (resolved.fileScoped())
            return failEmptyDeck(options.deck, deckIssueReportForFile(resolved.deckPath()), json,
                                 unreadableDeckMessage(options.deck, resolved.deckPath()));
        if (!resolved.resolved())
            return fail(unknownDeckMessage(options.deck), json);
        // A known Deck is scoped by its resolved id.
        const QString previewDeck = resolved.deckId();
        QVector<Card> cards = allCards(previewDecks, previewDeck);
        const bool deckHasNoCards = cards.isEmpty();
        if (!options.card.isEmpty()) {
            QVector<Card> filtered;
            for (const Card &card : cards)
                if (card.id == options.card)
                    filtered << card;
            cards = filtered;
        }
        if (cards.isEmpty()) {
            // A known Deck with no Cards gets the empty-Deck diagnostic; a
            // filtered miss on a Deck with Cards names the stale --card id.
            if (deckHasNoCards && QFileInfo::exists(resolved.deckPath()))
                return failEmptyDeck(options.deck, deckIssueReportForFile(resolved.deckPath()), json);
            return fail(QObject::tr("No such card: %1").arg(options.card), json);
        }

        constexpr double previewMathScale = 1.6;              // Match the review answer label size.
        const QString previewInk = QStringLiteral("#000000"); // HTML stays readable on light backgrounds.
        const bool html = options.format == QLatin1String("html");
        const bool markdown = options.format == QLatin1String("markdown");
        MathRenderer renderer;
        const auto renderPreviewField = [&](const QString &text) {
            if (html)
                return renderer.render(text, previewInk, previewMathScale);
            if (markdown)
                return text;
            return renderer.renderPlain(text);
        };
        QJsonArray items;
        QStringList lines;
        for (const Card &card : cards) {
            const QString question = renderPreviewField(card.question);
            const QString answer = renderPreviewField(card.answer);
            QJsonObject item;
            item.insert("id", card.id);
            item.insert(html ? QStringLiteral("questionHtml") : QStringLiteral("question"), question);
            item.insert(html ? QStringLiteral("answerHtml") : QStringLiteral("answer"), answer);
            items << item;
            lines << QStringLiteral("[%1]\nQ: %2\nA: %3").arg(card.id, question, answer);
        }
        QJsonObject object;
        object.insert("ok", true);
        object.insert("deck", options.deck);
        object.insert("format", options.format);
        object.insert("items", items);
        write(object, json, lines.join(QStringLiteral("\n\n")));
        return 0;
    }

    QString error;
    if (!backend.initialize(&error))
        return fail(error, options.json);
    const QVector<Deck> decks = backend.allDecks();
    const bool json = options.json;

    // Commands that act on an existing Deck ask the shared resolver for its
    // id. Empty input stays with the caller's all-Decks or Current-deck
    // fallback; the error text stays here while the resolver returns a reason.
    // A caller that defines a new Deck keeps its unresolved, raw name.
    const auto failDeckResolution = [&](const QString &requested, const DeckIdResolver::Outcome &resolved) {
        if (resolved.fileScoped())
            return fail(unreadableDeckMessage(requested, resolved.deckPath()), json);
        return fail(unknownDeckMessage(requested), json);
    };
    const auto resolveDeckId = [&](const QString &requested, bool allowNewDeck = false) -> std::optional<QString> {
        if (requested.isEmpty())
            return QString();
        const DeckIdResolver::Outcome resolved = DeckIdResolver::resolve(decks, backend.decksDirectory(), requested);
        if (!resolved.resolved()) {
            if (allowNewDeck)
                return requested;
            failDeckResolution(requested, resolved);
            return std::nullopt;
        }
        return resolved.deckId();
    };

    // Daily New numbers follow --deck, or the Current Deck when it is absent.
    // The JSON keys stay frozen; only the values become Deck-scoped. Read them
    // where used: `config` can change the allowance and day-start hour first.
    const auto dailyDeck = [&]() { return options.deck.isEmpty() ? backend.currentDeck() : options.deck; };
    // Count scopes are named explicitly: an empty Deck id is every Deck, and
    // the Current Deck is resolved here rather than inside the planner.
    const auto countScope = [](const QString &deckId) {
        return deckId.isEmpty() ? CountScope::allDecks() : CountScope::deck(deckId);
    };

    if (options.command == "check") {
        const DeckIdResolver::Outcome resolved = DeckIdResolver::resolve(decks, backend.decksDirectory(), options.deck);
        QVector<Deck> checkedDecks;
        QString targetPath;
        QString targetDeck;
        if (options.deck.isEmpty()) {
            checkedDecks = decks;
        } else if (resolved.resolved()) {
            targetDeck = resolved.deckId();
            targetPath = resolved.deckPath();
            for (const Deck &deck : decks) {
                if (deck.name == targetDeck)
                    checkedDecks << deck;
            }
        } else if (resolved.fileScoped()) {
            // A Deck file that load() skipped has no id; keep the old report
            // for that file rather than claiming the Deck is unknown.
            targetPath = resolved.deckPath();
            QString loadError;
            checkedDecks << DeckIO::load(targetPath, &loadError);
        } else {
            return fail(unknownDeckMessage(options.deck), json);
        }

        // Counts follow the resolved id, or the raw request when no loaded
        // Deck exists, so they stay scoped to the Cards just checked.
        const QString countDeck = resolved.resolved() ? resolved.deckId() : options.deck;
        const int total = allCards(checkedDecks, {}).size();
        const int due = backend.counts(countScope(countDeck)).dueNow();
        QJsonArray deckArray;
        for (const Deck &deck : checkedDecks) {
            QJsonObject object;
            object.insert("name", deck.name);
            object.insert("cards", deck.cards.size());
            deckArray << object;
        }
        QJsonArray mathWarnings;
        QStringList warningLines;
        if (options.math) {
            MathRenderer renderer;
            for (const Deck &deck : checkedDecks) {
                for (const Card &card : deck.cards) {
                    const auto checkField = [&](const QString &field, const QString &text) {
                        for (const QString &message : renderer.warnings(text)) {
                            QJsonObject warning;
                            warning.insert("card", card.id);
                            warning.insert("deck", deck.name);
                            warning.insert("field", field);
                            warning.insert("message", message);
                            mathWarnings << warning;
                            warningLines << QStringLiteral("%1 (%2.%3): %4").arg(card.id, deck.name, field, message);
                        }
                    };
                    checkField(QStringLiteral("question"), card.question);
                    checkField(QStringLiteral("answer"), card.answer);
                }
            }
        }

        const DeckIssueReport report = targetPath.isEmpty() ? deckIssueReport(backend.decksDirectory(), QString())
                                                            : deckIssueReportForFile(targetPath);
        const bool strictPassed = !options.strict || report.entries.isEmpty();

        QJsonObject object;
        object.insert("ok", report.errors == 0);
        if (options.strict)
            object.insert("strictPassed", strictPassed);
        object.insert("version", QString::fromLatin1(Config::kVersion));
        if (!options.deck.isEmpty())
            object.insert("deck", options.deck);
        object.insert("decks", deckArray);
        object.insert("cards", total);
        object.insert("due", due);
        object.insert("totalDue", backend.counts(countScope(countDeck)).totalDue());
        object.insert("newCardsOnStudyDay", backend.newCardsOnStudyDay(dailyDeck()));
        object.insert("newCardAllowance", backend.newCardAllowance());
        object.insert("retention", backend.desiredRetention());
        object.insert("dayStartHour", backend.dayStartHour());
        object.insert("math", backend.mathEngine());
        object.insert("decksDir", backend.decksDirectory());
        object.insert("database", backend.databasePath());
        object.insert("issues", report.entries);
        object.insert("issueCounts", issueCountsJson(report));
        if (options.math)
            object.insert("mathWarnings", mathWarnings);
        QString human = QObject::tr("%1 decks · %2 cards · %3 due · math: %4")
                            .arg(checkedDecks.size())
                            .arg(total)
                            .arg(due)
                            .arg(backend.mathEngine());
        human += QStringLiteral("\n%1 issues · %2 errors · %3 warnings")
                     .arg(report.entries.size())
                     .arg(report.errors)
                     .arg(report.warnings);
        if (!report.lines.isEmpty())
            human += QLatin1String("\n") + report.lines.join(QLatin1String("\n"));
        if (options.math) {
            human += QLatin1String("\n");
            human += warningLines.isEmpty() ? QObject::tr("No math warnings") : warningLines.join('\n');
        }
        write(object, json, human);
        return strictPassed ? 0 : 1;
    }

    if (options.command == "config") {
        // Validate every provided Setting before writing any of them. -1 is the
        // explicit "leave unchanged" sentinel; every other out-of-range value
        // fails the command instead of being silently ignored.
        if (options.retentionSet && options.retention != -1.0 &&
            (options.retention < Config::kMinRetention || options.retention > Config::kMaxRetention))
            return fail(QObject::tr("Retention must be between 0.70 and 0.99"), json);
        if (options.newCardAllowanceSet && options.newCardAllowance < -1)
            return fail(QObject::tr("New-card allowance must be 0 or more"), json);
        if (options.newCardAllowanceSet && options.newCardAllowance > Config::kMaxNewPerDay)
            return fail(QObject::tr("New-card allowance must be 9999 or less"), json);
        if (options.dayStartHourSet && (options.dayStartHour < -1 || options.dayStartHour > Config::kMaxDayStartHour))
            return fail(QObject::tr("Day start hour must be between 0 and 23"), json);
        // The QML setters report write failures as signals; the CLI must turn
        // them into a non-zero exit instead of claiming success.
        QString settingError;
        const QMetaObject::Connection connection =
            QObject::connect(&backend, &Backend::errorOccurred, &backend, [&](const QString &message) {
                if (settingError.isEmpty())
                    settingError = message;
            });
        if (options.newCardAllowanceSet && options.newCardAllowance >= 0)
            backend.setNewCardAllowance(options.newCardAllowance);
        if (options.dayStartHourSet && options.dayStartHour >= 0)
            backend.setDayStartHour(options.dayStartHour);
        if (options.retentionSet && options.retention > 0)
            backend.setDesiredRetention(options.retention);
        QObject::disconnect(connection);
        if (!settingError.isEmpty())
            return fail(settingError, json);

        QJsonObject object;
        object.insert("ok", true);
        object.insert("newCardAllowance", backend.newCardAllowance());
        object.insert("retention", backend.desiredRetention());
        object.insert("dayStartHour", backend.dayStartHour());
        object.insert("newCardsOnStudyDay", backend.newCardsOnStudyDay(dailyDeck()));
        object.insert("newRemaining", backend.newRemaining(dailyDeck()));
        write(object, json,
              QObject::tr("New-card allowance: %1 · new cards on Study day: %2 · desired retention: %3% · "
                          "day-start hour: %4")
                  .arg(backend.newCardAllowance())
                  .arg(backend.newCardsOnStudyDay(dailyDeck()))
                  .arg(qRound(backend.desiredRetention() * 100))
                  .arg(QStringLiteral("%1:00").arg(backend.dayStartHour(), 2, 10, QLatin1Char('0'))));
        return 0;
    }

    if (options.command == "stats") {
        const ReviewSummary summary = backend.reviewSummary();
        QJsonObject object;
        object.insert("ok", true);
        object.insert("totalRatings", summary.total);
        object.insert("studyDayRatings", summary.studyDayRatings);
        object.insert("studyDayGood", summary.studyDayGood);
        object.insert("streak", summary.streak);
        object.insert("newCardsOnStudyDay", backend.newCardsOnStudyDay(dailyDeck()));
        object.insert("newCardAllowance", backend.newCardAllowance());
        const DeckCounts allDecks = backend.counts(CountScope::allDecks());
        object.insert("due", allDecks.dueNow());
        object.insert("totalDue", allDecks.totalDue());
        object.insert("cards", allCards(decks, {}).size());
        object.insert("decks", decks.size());
        const int accuracy =
            summary.studyDayRatings > 0 ? qRound(100.0 * summary.studyDayGood / summary.studyDayRatings) : 0;
        write(object, json,
              QObject::tr("Ratings on Study day: %1 · %2% Good · %3-day Streak · %4 due")
                  .arg(summary.studyDayRatings)
                  .arg(accuracy)
                  .arg(summary.streak)
                  .arg(allDecks.dueNow()));
        return 0;
    }

    if (options.command == "forecast") {
        const std::optional<QString> forecastDeck = resolveDeckId(options.deck);
        if (!forecastDeck)
            return 1;
        const QVariantMap data = backend.forecast(*forecastDeck);
        const QVariantList dayValues = data.value(QStringLiteral("days")).toList();
        const QVariantMap sliceValues = data.value(QStringLiteral("slices")).toMap();
        QJsonArray days;
        for (const QVariant &value : dayValues) {
            const QVariantMap day = value.toMap();
            QJsonObject item;
            item.insert(QStringLiteral("date"), day.value(QStringLiteral("date")).toString());
            item.insert(QStringLiteral("count"), day.value(QStringLiteral("count")).toInt());
            days.append(item);
        }
        QJsonObject slices;
        for (const QString &key :
             {QStringLiteral("new"), QStringLiteral("learning"), QStringLiteral("young"), QStringLiteral("mature")})
            slices.insert(key, sliceValues.value(key).toInt());
        QJsonObject object;
        object.insert(QStringLiteral("ok"), true);
        object.insert(QStringLiteral("deck"), data.value(QStringLiteral("deck")).toString());
        object.insert(QStringLiteral("windowDays"), data.value(QStringLiteral("windowDays")).toInt());
        object.insert(QStringLiteral("days"), days);
        object.insert(QStringLiteral("slices"), slices);
        write(object, json,
              QObject::tr("%1-day forecast: %2 new · %3 learning · %4 young · %5 mature")
                  .arg(data.value(QStringLiteral("windowDays")).toInt())
                  .arg(slices.value(QStringLiteral("new")).toInt())
                  .arg(slices.value(QStringLiteral("learning")).toInt())
                  .arg(slices.value(QStringLiteral("young")).toInt())
                  .arg(slices.value(QStringLiteral("mature")).toInt()));
        return 0;
    }

    if (options.command == "use-deck") {
        if (options.path.isEmpty())
            return fail(QObject::tr("Name a Deck: omacards use-deck NAME."), json);
        const DeckIdResolver::Outcome resolved = DeckIdResolver::resolve(decks, backend.decksDirectory(), options.path);
        if (!resolved.resolved())
            return failDeckResolution(options.path, resolved);
        backend.selectDeck(resolved.deckId());
        QJsonObject object;
        object.insert("ok", true);
        object.insert("deck", resolved.deckId());
        write(object, json, QObject::tr("Using deck %1").arg(resolved.deckId()));
        return 0;
    }

    if (options.command == "decks" && options.path == "current") {
        const QString selected = backend.currentDeck();
        if (selected.isEmpty())
            return fail(QObject::tr("No current deck"), json);
        QJsonObject object;
        object.insert("ok", true);
        object.insert("deck", selected);
        write(object, json, selected);
        return 0;
    }

    if (options.command == "decks") {
        if (!options.path.isEmpty())
            return fail(QObject::tr("Unknown command: decks %1").arg(options.path), json);
        QJsonArray array;
        for (const Deck &deck : decks) {
            QJsonObject object;
            const DeckCounts counts = backend.counts(CountScope::deck(deck.name));
            object.insert("name", deck.name);
            object.insert("path", deck.path);
            object.insert("cards", deck.cards.size());
            object.insert("due", counts.dueNow());
            object.insert("scheduledDue", counts.scheduledDue);
            object.insert("totalDue", counts.totalDue());
            array << object;
        }
        QJsonObject object;
        object.insert("ok", true);
        object.insert("decks", array);
        QStringList lines;
        for (const Deck &deck : decks)
            lines << QString("%1 — %2 cards, %3 due")
                         .arg(deck.name)
                         .arg(deck.cards.size())
                         .arg(backend.counts(CountScope::deck(deck.name)).dueNow());
        write(object, json, lines.join('\n'));
        return 0;
    }

    if (options.command == "cards") {
        const std::optional<QString> deckId = resolveDeckId(options.deck);
        if (!deckId)
            return 1;
        const QString targetDeck = deckId.value_or(QString());
        QJsonArray array;
        for (const Card &card : allCards(decks, targetDeck))
            array << cardJson(card);
        QJsonObject object;
        object.insert("ok", true);
        object.insert("cards", array);
        QStringList lines;
        for (const Card &card : allCards(decks, targetDeck))
            lines << QString("[%1] %2 → %3").arg(card.id, card.question, card.answer);
        write(object, json, lines.join('\n'));
        return 0;
    }

    if (options.command == "search") {
        const std::optional<QString> searchDeck = resolveDeckId(options.deck);
        if (!searchDeck)
            return 1;
        const QVector<Card> matches = backend.searchCards(options.path, searchDeck.value_or(QString()));
        QJsonArray array;
        for (const Card &card : matches)
            array << cardJson(card);
        QJsonObject object;
        object.insert("ok", true);
        object.insert("count", matches.size());
        object.insert("cards", array);
        QStringList lines;
        for (const Card &card : matches)
            lines << QString("[%1] %2 → %3").arg(card.id, card.question, card.answer);
        write(object, json, lines.join('\n'));
        return 0;
    }

    if (options.command == "add-deck") {
        if (options.path.isEmpty())
            return fail(QObject::tr("Give a deck name"), json);
        if (!backend.createDeck(options.path, &error, options.description))
            return fail(error, json);
        QJsonObject object;
        object.insert("ok", true);
        object.insert("deck", options.path);
        write(object, json, QObject::tr("Created deck %1").arg(options.path));
        return 0;
    }

    if (options.command == "add-cards") {
        if (options.deck.isEmpty())
            return fail(missingDeckMessage(), json);
        // A new Deck keeps the requested name; an existing one keeps its id.
        const std::optional<QString> writeDeck = resolveDeckId(options.deck.trimmed(), true);
        if (!writeDeck)
            return 1;
        QByteArray bytes;
        if (!readCardInput(options, &bytes, &error))
            return fail(error, json);
        QVector<CardDraft> drafts;
        QString description;
        if (!parseCardDrafts(bytes, options.description, &drafts, &description, &error))
            return fail(error, json);
        QStringList ids;
        if (!backend.createCards(*writeDeck, drafts, &description, &ids, &error))
            return fail(error, json);

        // Reloaded after the write so an implicitly created Deck has the same
        // stored path that decks --json reports. The resolver's file fallback
        // covers a Deck that load() skips after the write; only the written
        // Deck is linted.
        const DeckIdResolver::Outcome written =
            DeckIdResolver::resolve(backend.allDecks(), backend.decksDirectory(), *writeDeck);
        const QString writtenPath = written.deckPath();
        const DeckIssueReport report = deckIssueReportForFile(writtenPath);

        QJsonArray idArray;
        for (const QString &id : ids)
            idArray << id;
        QJsonObject object;
        object.insert("ok", true);
        object.insert("deck", options.deck);
        object.insert("created", drafts.size());
        object.insert("ids", idArray);
        object.insert("path", writtenPath);
        object.insert("issueCounts", issueCountsJson(report));
        write(object, json, QObject::tr("Added %1 cards to %2").arg(drafts.size()).arg(options.deck));
        return 0;
    }

    if (options.command == "add-card") {
        if (options.question.isEmpty())
            return fail(QObject::tr("Use --question / -q"), json);
        // A marker is enough to choose Cloze, but an explicit --type always
        // wins so a literal marker can still be stored as Basic text.
        const QString type = options.typeSet
                                 ? options.type
                                 : (DeckIO::hasClozeMarker(options.question) ? QStringLiteral("cloze") : options.type);
        if (type == QLatin1String("cloze") && !DeckIO::hasClozeMarker(options.question))
            return fail(clozeMarkerRequiredMessage(), json);
        if (Domain::cardTypeFromString(type) != CardType::Cloze && options.answer.trimmed().isEmpty())
            return fail(QObject::tr("Use --answer / -a"), json);
        const std::optional<QString> writeDeck = resolveDeckId(options.deck.trimmed(), true);
        if (!writeDeck)
            return 1;
        CardDraft draft;
        draft.question = options.question;
        draft.answer = options.answer;
        draft.type = type;
        draft.tags = options.tags.split(',', Qt::SkipEmptyParts);
        QStringList ids;
        if (!backend.createCards(*writeDeck, {draft}, nullptr, &ids, &error))
            return fail(error, json);
        const Card *created = nullptr;
        for (const Deck &deck : backend.allDecks())
            for (const Card &card : deck.cards)
                if (card.id == ids.value(0)) {
                    created = &card;
                    break;
                }
        if (!created)
            return fail(QObject::tr("Cannot find created card in deck %1").arg(options.deck), json);
        QJsonObject object;
        object.insert("ok", true);
        object.insert("id", created->id);
        object.insert("card", cardJson(*created));
        write(object, json, QObject::tr("Added card"));
        return 0;
    }

    if (options.command == "edit-card") {
        if (options.card.isEmpty())
            return fail(QObject::tr("Use --card / -c"), json);
        const std::optional<QString> lookupDeck = resolveDeckId(options.deck, true);
        if (!lookupDeck)
            return 1;
        const QVector<Card> cards = allCards(decks, *lookupDeck);
        const Card *target = nullptr;
        for (const Card &card : cards)
            if (card.id == options.card)
                target = &card;
        if (!target)
            return fail(QObject::tr("No such card: %1").arg(options.card), json);

        const QString question = options.questionSet ? options.question : target->question;
        const QString answer = options.answerSet ? options.answer : target->answer;
        const QString type = options.typeSet ? options.type : Domain::toString(target->type);
        // Only an explicit Cloze request needs the marker check; a tag-only
        // edit of an existing Cloze card keeps its current validation.
        if (options.typeSet && type == QLatin1String("cloze") && !DeckIO::hasClozeMarker(question))
            return fail(clozeMarkerRequiredMessage(), json);
        QString tags;
        if (options.tagsSet) {
            tags = options.tags;
        } else {
            tags = target->tags.join(", ");
        }
        const QString deckName = options.deck.isEmpty() ? target->deck : *lookupDeck;
        QString finalId;
        if (!backend.modifyCard(deckName, options.card, question, answer, type, tags, &error, &finalId))
            return fail(error, json);

        const Card *updated = nullptr;
        for (const Deck &deck : backend.allDecks())
            for (const Card &card : deck.cards)
                if (card.id == finalId) {
                    updated = &card;
                    break;
                }

        QJsonObject object;
        object.insert("ok", true);
        object.insert("id", finalId.isEmpty() ? options.card : finalId);
        if (updated)
            object.insert("card", cardJson(*updated));
        write(object, json, QObject::tr("Updated card %1").arg(options.card));
        return 0;
    }

    if (options.command == "delete-card") {
        if (options.card.isEmpty())
            return fail(QObject::tr("Use --card / -c"), json);
        const std::optional<QString> deckId = resolveDeckId(options.deck, true);
        if (!deckId)
            return 1;
        QString deckName = *deckId;
        if (deckName.isEmpty()) {
            for (const Deck &deck : decks)
                for (const Card &card : deck.cards)
                    if (card.id == options.card)
                        deckName = deck.name;
            if (deckName.isEmpty())
                return fail(QObject::tr("No such card: %1").arg(options.card), json);
        }
        if (!backend.deleteCard(deckName, options.card, &error))
            return fail(error, json);
        QJsonObject object;
        object.insert("ok", true);
        object.insert("id", options.card);
        write(object, json, QObject::tr("Removed card %1").arg(options.card));
        return 0;
    }

    if (options.command == "delete-deck") {
        const QString name = options.path.isEmpty() ? options.deck : options.path;
        if (name.isEmpty())
            return fail(QObject::tr("Give a deck name"), json);
        if (!backend.removeDeck(name, &error))
            return fail(error, json);
        QJsonObject object;
        object.insert("ok", true);
        object.insert("deck", name);
        write(object, json, QObject::tr("Removed deck %1").arg(name));
        return 0;
    }

    if (options.command == "rename-deck") {
        if (options.path.isEmpty() || options.newName.isEmpty())
            return fail(QObject::tr("Give the old and new deck names"), json);
        DeckRename::Result result;
        if (!backend.renameDeck(options.path, options.newName, &result, &error))
            return fail(error, json);
        QJsonObject object;
        object.insert("ok", true);
        object.insert("deck", result.name);
        object.insert("path", result.path);
        object.insert("renamedCards", result.cards);
        object.insert("preservedIds", result.preservedIds);
        write(object, json, QObject::tr("Renamed deck %1 to %2").arg(options.path, result.name));
        return 0;
    }

    if (options.command == "edit-deck") {
        const QString name = options.path.trimmed();
        if (name.isEmpty())
            return fail(QObject::tr("Give a deck name"), json);
        if (!options.descriptionSet)
            return fail(QObject::tr("Use --description TEXT"), json);
        const std::optional<QString> deckId = resolveDeckId(name);
        if (!deckId)
            return 1;
        const QString targetId = *deckId;
        QString targetPath;
        for (const Deck &deck : decks) {
            if (deck.name == targetId) {
                targetPath = deck.path;
                break;
            }
        }
        if (!backend.setDeckDescription(targetId, options.description, &error))
            return fail(error, json);

        // backend refreshes after the write, so the stored Deck supplies the
        // trimmed description reported in the JSON response.
        QString description = options.description.trimmed();
        for (const Deck &deck : backend.allDecks()) {
            if (deck.path == targetPath) {
                description = deck.description;
                break;
            }
        }
        QJsonObject object;
        object.insert("ok", true);
        object.insert("deck", name);
        object.insert("path", targetPath);
        object.insert("description", description);
        write(object, json, QObject::tr("Updated description of deck %1").arg(name));
        return 0;
    }

    if (options.command == "import") {
        if (options.path.isEmpty())
            return fail(QObject::tr("Give a file to import"), json);
        if (options.path.endsWith(QStringLiteral(".json"), Qt::CaseInsensitive)) {
            QFile file(options.path);
            if (!file.open(QIODevice::ReadOnly))
                return fail(QObject::tr("Cannot read: %1").arg(options.path), json);
            QVector<CardDraft> drafts;
            QString description;
            if (!parseCardDrafts(file.readAll(), options.description, &drafts, &description, &error))
                return fail(error, json);
            const QString target = options.deck.isEmpty() ? QFileInfo(options.path).completeBaseName() : options.deck;
            QStringList ids;
            if (!backend.createCards(target, drafts, &description, &ids, &error))
                return fail(error, json);
            QJsonObject object;
            object.insert("ok", true);
            object.insert("file", options.path);
            object.insert("deck", target);
            object.insert("cards", drafts.size());
            write(object, json, QObject::tr("Imported %1 cards from %2").arg(drafts.size()).arg(options.path));
            return 0;
        }
        DeckImport::Result report;
        if (!backend.importFile(options.path, options.deck, &error, &report))
            return fail(error, json);
        QJsonObject object;
        object.insert("ok", true);
        object.insert("file", options.path);
        object.insert("deck", report.deckName);
        object.insert("cards", report.cards.size());
        object.insert("skipped", report.skipped);
        QJsonArray problems;
        for (const QString &problem : report.problems)
            problems << problem;
        object.insert("problems", problems);
        write(object, json,
              report.skipped > 0
                  ? QObject::tr("Imported %1 cards, skipped %2").arg(report.cards.size()).arg(report.skipped)
                  : QObject::tr("Imported %1 cards").arg(report.cards.size()));
        return 0;
    }

    if (options.command == "due") {
        const std::optional<QString> dueDeck = resolveDeckId(options.deck);
        if (!dueDeck)
            return 1;
        const QString targetDeck = dueDeck.value_or(QString());
        const QVector<Card> cards = backend.dueCards(targetDeck);
        QJsonArray array;
        for (const Card &card : cards)
            array << cardJson(card);
        QJsonObject object;
        object.insert("ok", true);
        object.insert("count", cards.size());
        object.insert("totalDue", backend.counts(countScope(targetDeck)).totalDue());
        object.insert("cards", array);
        write(object, json, QString::number(cards.size()));
        return 0;
    }

    if (options.command == "review") {
        // #195: a named Deck that fails to resolve reports the same Deck failure
        // as cards, warm and cram, because the Deck is what is missing. A Deck
        // that resolves keeps the Card-miss error: the Card id is then the gap.
        const DeckIdResolver::Outcome resolved = DeckIdResolver::resolve(decks, backend.decksDirectory(), options.deck);
        if (!options.deck.isEmpty() && !resolved.resolved())
            return failDeckResolution(options.deck, resolved);
        const QVector<Card> cards = allCards(decks, resolved.resolved() ? resolved.deckId() : options.deck);
        const Card *target = nullptr;
        for (const Card &card : cards)
            if (card.id == options.card)
                target = &card;
        if (!target)
            return fail(QObject::tr("No such card: %1").arg(options.card), json);
        const Rating rating = Domain::ratingFromInt(options.rating);
        if (rating == Rating::Invalid)
            return fail(QObject::tr("Rating must be 1 (Again) or 3 (Good)"), json);

        // Backend::initialize() already opened this connection; a second Store
        // on the same file would repeat the full scheduling read.
        StoreRatingAdapter storeAdapter(backend.store());
        RatingRecording recording(storeAdapter);
        const RatingRecording::Result result =
            recording.record(*target, rating, backend.desiredRetention(), QDateTime::currentMSecsSinceEpoch());
        if (!result.ok) {
            const QHash<QString, QString> wrappers = readCliWrappers();
            const QString message = result.failurePhase == RatingRecording::FailurePhase::SchedulingRead
                                        ? wrappers.value(QStringLiteral("read_scheduling"))
                                        : wrappers.value(QStringLiteral("record_rating"));
            return fail(message.arg(result.storeError), json);
        }

        QJsonObject object;
        object.insert("ok", true);
        object.insert("id", target->id);
        object.insert("rating", Domain::toInt(rating));
        object.insert("intervalDays", result.intervalDays);
        object.insert("due", result.state.due);
        object.insert("stability", result.state.stability);
        object.insert("difficulty", result.state.difficulty);
        write(object, json, QObject::tr("Next due in %1 day(s)").arg(result.intervalDays));
        return 0;
    }

    if (options.command == "cram") {
        // A Deck file name resolves to the same Card set as the written Deck
        // name. Failures name their cause instead of an empty Card set.
        const DeckIdResolver::Outcome resolved = DeckIdResolver::resolve(decks, backend.decksDirectory(), options.deck);
        // An unnamed Deck means every Deck, so only a named failure reports.
        if (!options.deck.isEmpty() && !resolved.resolved())
            return failDeckResolution(options.deck, resolved);
        const QVector<Card> cards = allCards(decks, resolved.resolved() ? resolved.deckId() : options.deck);
        if (cards.isEmpty())
            return fail(emptyDeckMessage(options.deck), json);
        QVector<Card> ordered = cards;
        std::sort(ordered.begin(), ordered.end(), [](const Card &a, const Card &b) { return a.id < b.id; });
        InSessionProgression progression;
        progression.buildCram(ordered);

        const int steps = qMax(1, options.steps);
        int good = 0;
        for (int step = 0; step < steps; ++step) {
            const InSessionProgression::NextResult current = progression.next(0);
            const Rating rating = (step % 4 == 3) ? Rating::Again : Rating::Good;
            progression.advanceCram(current.cardId, rating);
            if (rating == Rating::Good)
                ++good;
        }
        QJsonObject object;
        object.insert("ok", true);
        object.insert("ratings", steps);
        object.insert("good", good);
        object.insert("leitnerBox", progression.currentLeitnerBox()); // already 1-based
        write(object, json,
              QObject::tr("%1 reviews · %2 Good · box %3").arg(steps).arg(good).arg(progression.currentLeitnerBox()));
        return 0;
    }

    if (options.command == "skill") {
        const QString action = options.path.isEmpty() ? QString("install") : options.path;
        if (action != "install")
            return fail(QObject::tr("Usage: omacards skill install | omacards skill status"), json);
        const SkillStatus before = readSkillStatus();
        QFile bundled(QStringLiteral(":/skill/SKILL.md"));
        if (!bundled.open(QIODevice::ReadOnly))
            return fail(QObject::tr("The bundled agent skill is missing"), json);
        const QString path = skillTargetPath();
        QDir().mkpath(QFileInfo(path).absolutePath());
        QFile output(path);
        if (!output.open(QIODevice::WriteOnly | QIODevice::Truncate) || output.write(bundled.readAll()) < 0)
            return fail(QObject::tr("Cannot write %1").arg(path), json);
        QJsonObject object;
        object.insert("ok", true);
        object.insert("installed", true);
        object.insert("path", path);
        object.insert("changed", !before.matches);
        write(object, json, QObject::tr("Installed agent skill to %1").arg(path));
        return 0;
    }

    return fail(QObject::tr("Unknown command: %1").arg(options.command), json);
}

} // namespace Cli
