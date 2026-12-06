#pragma once

#include "deck.h"

#include <QString>
#include <QStringList>

// Parsers for external card formats. They only produce card drafts; applying
// them to decks and scheduling state is done in DeckRepository, reached through Backend.
namespace DeckImport {

struct Result {
    QString deckName;
    QVector<CardDraft> cards;
    int skipped = 0;
    QStringList problems;
};

bool file(const QString &path, const QString &deckName, const QString &decksDir, Result *result,
          QString *error = nullptr);
bool csv(const QString &path, const QString &deckName, Result *result, QString *error = nullptr);
bool apkg(const QString &path, const QString &deckName, const QString &decksDir, Result *result,
          QString *error = nullptr);

} // namespace DeckImport
