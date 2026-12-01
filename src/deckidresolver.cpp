#include "deckidresolver.h"

#include <QDir>
#include <QFileInfo>

DeckIdResolver::Outcome DeckIdResolver::resolve(const QVector<Deck> &decks, const QString &decksDirectory,
                                                const QString &requestedDeck) {
    if (requestedDeck.isEmpty())
        return {};
    for (const Deck &deck : decks) {
        if (deck.name == requestedDeck)
            return {deck.name, deck.path};
    }

    const QDir dir(decksDirectory);
    const QString base = DeckIO::safeFileName(requestedDeck);
    for (const QString &suffix : {QStringLiteral(".txt"), QStringLiteral(".deck")}) {
        const QString candidate = dir.filePath(base + suffix);
        for (const Deck &deck : decks) {
            if (deck.path == candidate)
                return {deck.name, deck.path};
        }
        // A Deck file the loader skipped still has a path to lint, but it
        // cannot name a Deck id. The outcome marks it file-scoped.
        if (QFileInfo::exists(candidate))
            return Outcome::skippedFile(candidate);
    }
    return {};
}
