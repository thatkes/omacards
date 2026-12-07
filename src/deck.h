#pragma once

#include "domain.h"

#include <QByteArray>
#include <QMetaType>
#include <QString>
#include <QStringList>
#include <QVector>

struct Card {
    QString id; // stable hash of deck + question + answer, or an explicit id
    QString question;
    QString answer;
    QString deck;
    CardTypeValue type; // typed kind plus the exact boundary text
    QStringList tags;
    bool explicitId = false; // an `id:` line pins identity across edits
};

struct Deck {
    QString name;
    QString path;
    QString description;
    QVector<Card> cards;
};

struct CardDraft {
    QString question;
    QString answer;
    QString type = "basic"; // basic | cloze
    QStringList tags;
};

struct DeckIssue {
    QString path;                                 // deck file the issue belongs to
    QString card;                                 // card id, when the issue is about a card
    int line = 0;                                 // 1-based line in the deck file, when known
    QString severity = QStringLiteral("warning"); // error | warning
    QString message;
    QString hint;
};

Q_DECLARE_METATYPE(Card)
Q_DECLARE_METATYPE(Deck)

namespace DeckIO {
QVector<Deck> loadAll(const QString &directory, QString *error = nullptr);
QVector<DeckIssue> lint(const QString &directory);
QVector<DeckIssue> lintFile(const QString &path);
// Lints bytes already read from `path`; never opens the file itself. The parse
// is shared with load() so callers writing a Deck can lint their own bytes.
QVector<DeckIssue> lintBytes(const QString &path, const QByteArray &bytes);
Deck load(const QString &path, QString *error = nullptr);
QString serialize(const Deck &deck);
bool save(const Deck &deck, QString *error = nullptr);
// When `written` is non-null it receives the exact bytes committed to disk.
bool save(const Deck &deck, QByteArray *written, QString *error = nullptr);
QString cardId(const Card &card);
QString contentHash(const Card &card);
QString safeFileName(const QString &name);
// True when the Question holds at least one well-formed Cloze marker. A marker
// payload may hold balanced braces, so \frac{a}{b} and ^{n-1} are Cloze text.
bool hasClozeMarker(const QString &question);
// 1-based column of the first marker that opened but never closed, or 0 when
// the text holds no marker-looking opener at all.
int clozeProblemColumn(const QString &text);
// Drop any ::hint and number every marker as c1, keeping payload braces
// intact. Anki imports use this so their cloze shape matches the Deck format.
QString normalizeClozeMarkers(const QString &text);
QString displayQuestion(const Card &card);
QString displayAnswer(const Card &card);
} // namespace DeckIO
