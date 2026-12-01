#pragma once

#include "deck.h"

#include <QString>
#include <QVector>

#include <optional>

// Answers one Deck id for a requested Deck, or one failure the caller reports
// as a whole. A caller asks whether the request resolved and whether the
// failure is file-scoped; it never switches on a raw reason. Human failure text
// stays in the CLI. The Deck file path is for file-level linting, never a
// second Deck identity. No Backend or QObject dependency.
class DeckIdResolver {
public:
    class Outcome {
    public:
        // The only thing an acting caller needs. False for an empty request as
        // well as for a request that names no Deck.
        bool resolved() const { return m_deckId.has_value(); }
        // Precondition: resolved(). The canonical Deck id to act on.
        const QString &deckId() const { return *m_deckId; }
        // True when the request named a Deck file that exists but the loader
        // skipped: the caller reports that file rather than an unknown Deck.
        bool fileScoped() const { return m_fileScoped; }
        // The chosen Deck's file, or the skipped file for a file-scoped
        // failure; empty when the request names no Deck at all.
        const QString &deckPath() const { return m_deckPath; }

    private:
        friend class DeckIdResolver;

        Outcome() = default;
        Outcome(const QString &deckId, const QString &deckPath) : m_deckId(deckId), m_deckPath(deckPath) {}
        static Outcome skippedFile(const QString &path) {
            Outcome outcome;
            outcome.m_fileScoped = true;
            outcome.m_deckPath = path;
            return outcome;
        }

        std::optional<QString> m_deckId;
        bool m_fileScoped = false;
        QString m_deckPath;
    };

    static Outcome resolve(const QVector<Deck> &decks, const QString &decksDirectory, const QString &requestedDeck);
};
