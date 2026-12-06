# Changelog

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
