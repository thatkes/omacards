# Changelog

## Unreleased

### Study

- Test mode (`T`, and a Test me button on Home) runs through the Current Deck
  once without scheduling anything. The summary lists what you missed and can
  cram only those cards or copy them into a new deck.
- `A` on Home studies every deck's due cards.
- A Cloze card's answer is now the text the blanks hide, and a hidden blank is
  `[…]` instead of a dotted run that showed the answer's length.

### Library

- The Current Deck carries the same check as the deck switcher. Clicking a deck
  browses it read-only; Enter on the deck list or the Switch button makes it
  Current.
- `P` previews the selected card.

### Deck authoring

- Cloze payloads may hold balanced braces, so `{{c1::\(\frac{a}{b}\)}}` and
  `{{c1::x^{n-1}}}` parse; a marker that never closes is an error that names
  its column.
- A Cloze card with no marker is an error at import and write time instead of
  a warning that only `--strict` caught; Anki imports skip just that note and
  report it.
- One math warning per card and macro, even when the macro appears in both the
  question and the answer.
- `omacards validate PATH` checks a deck file without writing it; `--strict`
  also fails on warnings.

### Agent CLI

- `decks` rows report `due` with the New-card allowance applied, matching
  `due`, `check` and `stats`, and add `scheduledDue` and `totalDue` so the old
  unclamped number stays available.

### Shortcuts and dialogs

- `/` opens the shortcut overlay wherever a screen does not use it, and the
  overlay closes with `/` too.
- Dialog fields, the Basic/Cloze and import-target selectors, the import format
  note and the library search share one styled field look.

## 1.0.0

First tagged release.

### Study

- Review mode schedules with FSRS-5 and rates with Again and Good.
- Cram mode runs endless in-session Leitner boxes (1, 2, 4, 8, 16 cards);
  Again resets a card to box 1.
- The New-card allowance, Day-start hour and Desired retention apply from the
  Settings screen and `omacards config`.
- Stats cover the current Study day and session; `omacards forecast` reports
  the next 90 days.

### Decks and cards

- Decks are plain text under `~/.local/share/omacards/decks/`; scheduling lives
  in a SQLite sidecar at `~/.local/share/omacards/state.db`.
- The library searches questions, answers and tags, and card and deck edits are
  undoable.
- Import accepts CSV, TSV and Anki `.apkg` files, including Cloze notes,
  template-selected fields and referenced images.
- Math in `\(...\)` or `$$...$$` renders to a cached SVG when a TeX toolchain is
  available; the SVG is recolored for the active Omarchy theme.
- The window follows the active Omarchy theme and keyboard shortcuts cover the
  core flows.

### Agent CLI

- Every headless command accepts `--json`.
- Deck-writing commands restore the previous file when a write would add an
  Error.
- `omacards skill install` writes the bundled agent skill to
  `~/.agents/skills/omacards/SKILL.md`.

### Known limits

- Single-dollar `$...$` math is not a rendered delimiter; it stays literal.
- A Cloze marker that contains LaTeX braces, such as `{{c1::\(\frac{a}{b}\)}}`,
  does not register as Cloze.
- Import adds cards; it does not update existing cards in place.
- An `.apkg` note imports only its first card template; reverse templates are
  not expanded into extra cards.
- Anki audio is not played; `[sound:...]` markers are dropped on import.
- Undo covers GUI edits and imports only, not CLI writes.
- Without a TeX toolchain, math falls back to Unicode.

### Upgrading

- Deck files are plain text and stay readable. `state.db` holds scheduling
  state, review history and settings; deleting it does not delete cards, but it
  does discard that state.
- The package installs the binary, launcher entry and icon only. Run
  `omacards skill install` after installing to add the agent skill.
