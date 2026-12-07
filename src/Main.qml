import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Dialogs
import QtQuick.Layouts

// Main.qml map. Names, not line numbers, so this stays true after edits.
// keyHandler - one Keys.onPressed for every screen
// deck selector - shared trigger and Candidate deck popup on Home and Study
// study - study Panel with the Flashcard viewport, edge fades, end hint and reveal MouseArea
// library - deckList and cardView ListViews
// settings - ScrollView
// help overlay - keyboard Repeater
// stats overlay - nine Stats rows plus two independent Forecast modules

ApplicationWindow {
    id: win
    width: 960
    height: 680
    minimumWidth: 760
    minimumHeight: 540
    visible: true
    title: qsTr("omacards")
    color: theme.background

    Material.theme: theme.dark ? Material.Dark : Material.Light
    Material.accent: theme.accent
    Material.roundedScale: theme.radius

    readonly property color text: theme.foreground
    readonly property color soft: theme.soft
    readonly property color muted: theme.muted
    readonly property color panel: theme.panel
    readonly property color raised: theme.raised
    readonly property color border: theme.border
    readonly property color accentInk: theme.accentForeground
    readonly property var screenOrder: ["home", "study", "library", "settings"]
    readonly property int screenIndex: Math.max(0, screenOrder.indexOf(screen))

    // Keys each screen handles in its own switch inside keyHandler. A global
    // fallback such as / → help consults this table, so teaching a screen a new
    // key is one switch case plus one entry here and the fallback follows.
    readonly property var screenShortcutKeys: ({
        home: [Qt.Key_BracketLeft, Qt.Key_BracketRight, Qt.Key_Space, Qt.Key_Return,
               Qt.Key_Enter, Qt.Key_R, Qt.Key_C, Qt.Key_A, Qt.Key_T],
        study: [Qt.Key_Space, Qt.Key_Return, Qt.Key_Enter, Qt.Key_Up, Qt.Key_Down,
                Qt.Key_K, Qt.Key_J, Qt.Key_1, Qt.Key_A, Qt.Key_Left, Qt.Key_2, Qt.Key_G,
                Qt.Key_Right, Qt.Key_R, Qt.Key_C, Qt.Key_M, Qt.Key_BracketLeft,
                Qt.Key_BracketRight, Qt.Key_T],
        library: [Qt.Key_J, Qt.Key_Down, Qt.Key_K, Qt.Key_Up, Qt.Key_Return, Qt.Key_Enter,
                  Qt.Key_Delete, Qt.Key_Backspace, Qt.Key_Slash, Qt.Key_P],
        settings: []
    })
    function screenHandlesKey(key) {
        const keys = win.screenShortcutKeys[win.screen]
        return !!keys && keys.indexOf(key) >= 0
    }

    property string screen: "home"
    property bool helpVisible: false
    property bool statsVisible: false
    property var statsData: ({})
    property var forecastDays: []
    property var forecastSlices: ({})
    property string editCardId: ""
    property string pendingDeck: ""
    property string pendingLibraryDeck: ""
    property string noticeMessage: ""
    property int cardIndex: 0
    // Set only while the Library was opened from Study, so B and Escape can
    // return without touching the Study session.
    property bool libraryReturnToStudy: false
    property string lastPresentedStudyState: ""
    readonly property bool cramDistributionVisible: backend.mode === "cram" && cramQueueHasCards()

    // Each arriving math result notifies both rich-text bindings. Keep the
    // scaled markup so an unchanged html/width pair is scanned only once.
    property var imageScaleCache: ({})

    function withAlpha(color, alpha) {
        return Qt.rgba(color.r, color.g, color.b, alpha)
    }

    function clampedRadius(cap) {
        return Math.min(cap, theme.radius)
    }

    // The Library's visible Cards follow a browsed Deck when one is chosen, so
    // every index helper reads the same list the ListView shows.
    function libraryCards() {
        return backend.libraryCardList
    }

    function libraryDeckName() {
        return backend.libraryDeck.length > 0 ? backend.libraryDeck : backend.currentDeck
    }

    // The Library lists decks in file order, not selector order, so its rows
    // need their own index lookup.
    function libraryDeckIndex(name) {
        const list = backend.deckList
        for (let i = 0; i < list.length; ++i) {
            if (list[i].name === name)
                return i
        }
        return -1
    }

    // Looking at another Deck never switches: only Enter or the Switch button
    // commits, and editing stays off while a Deck is only being browsed.
    function browseDeck(name) {
        backend.libraryDeck = name === backend.currentDeck ? "" : name
        cardIndex = 0
        deckList.currentIndex = Math.max(0, win.libraryDeckIndex(name))
    }

    function switchToBrowsedDeck() {
        if (backend.libraryDeck.length > 0)
            requestDeckSwitch(backend.libraryDeck)
    }

    function clampCardIndex() {
        const count = win.libraryCards().length
        cardIndex = count === 0 ? 0 : Math.min(Math.max(cardIndex, 0), count - 1)
    }

    function cramQueueHasCards() {
        const counts = backend.boxDistribution
        for (let i = 0; i < counts.length; ++i)
            if (counts[i] > 0)
                return true
        return false
    }

    function closeDeckPicker() {
        if (homePicker && homePicker.open)
            homePicker.close()
        if (studyPicker && studyPicker.open)
            studyPicker.close()
    }

    function startStudy(mode) {
        closeDeckPicker()
        libraryReturnToStudy = false
        backend.setMode(mode)
        backend.refresh()
        screen = "study"
        keyHandler.forceActiveFocus()
    }

    // R and the Study Review button share this path. With an empty Review
    // queue the session adds session-only New cards; everywhere else it keeps
    // the old start-study behaviour.
    function reviewAction() {
        closeDeckPicker()
        if (backend.mode === "review" && !backend.hasCard) {
            backend.reviewWhenEmpty(5)
            keyHandler.forceActiveFocus()
            return
        }
        startStudy("review")
    }

    // The Home button widens the Study start path for one Study session. Current
    // Deck is untouched, so every other entry point keeps its usual scope.
    function studyAllDue() {
        closeDeckPicker()
        backend.startAllDue()
        resetStudyScroll()
        screen = "study"
        keyHandler.forceActiveFocus()
    }

    // A Test runs through the Current Deck once and schedules nothing. T burns
    // a fresh run; the summary hands its misses to Cram or to a new Deck.
    function startTest() {
        closeDeckPicker()
        backend.startTest()
        resetStudyScroll()
        screen = "study"
        keyHandler.forceActiveFocus()
    }

    function studyTestMissed() {
        backend.studyTestMissed()
        resetStudyScroll()
        keyHandler.forceActiveFocus()
    }

    // Library preview shows the Flashcard as Study presents it, without
    // starting a session or touching scheduling state.
    function previewCard(card) {
        if (!card)
            return
        cardPreviewDialog.previewQuestion = card.displayQuestion || card.question
        cardPreviewDialog.previewAnswer = card.displayAnswer || card.answer
        cardPreviewDialog.previewMeta = [card.tags, card.dueText]
                .filter(function(part) { return part && part.length > 0 })
                .join(" · ")
        cardPreviewDialog.open()
    }

    function previewSelectedCard() {
        previewCard(win.selectedCard())
    }

    function clearLibraryFilter() {
        if (backend.cardFilter.length > 0 || librarySearch.text.length > 0) {
            backend.setCardFilter("")
            librarySearch.text = ""
        }
    }

    // A Deck click from the Library. When the Library was opened from Study,
    // a switch ends that session, so it asks first instead of replacing it
    // silently. The filter belongs to the previous Deck and is cleared.
    function requestDeckSwitch(name) {
        if (name === backend.currentDeck)
            return
        if (libraryReturnToStudy) {
            pendingLibraryDeck = name
            deckSwitchDialog.open()
            return
        }
        clearLibraryFilter()
        backend.selectDeck(name)
        deckList.currentIndex = Math.max(0, win.libraryDeckIndex(name))
        cardIndex = 0
    }

    function confirmDeckSwitch() {
        if (pendingLibraryDeck.length === 0)
            return
        clearLibraryFilter()
        backend.selectDeck(pendingLibraryDeck)
        deckList.currentIndex = Math.max(0, win.libraryDeckIndex(pendingLibraryDeck))
        pendingLibraryDeck = ""
        cardIndex = 0
        deckSwitchDialog.close()
    }

    function goHome() {
        closeDeckPicker()
        clearLibraryFilter()
        backend.libraryDeck = ""
        libraryReturnToStudy = false
        screen = "home"
        helpVisible = false
        statsVisible = false
        keyHandler.forceActiveFocus()
    }

    function openLibrary() {
        closeDeckPicker()
        libraryReturnToStudy = false
        backend.libraryDeck = ""
        backend.refresh()
        screen = "library"
        clampCardIndex()
        keyHandler.forceActiveFocus()
    }

    function selectLibraryCardById(id) {
        const list = win.libraryCards()
        for (let i = 0; i < list.length; ++i) {
            if (list[i].id === id) {
                cardIndex = i
                cardView.positionViewAtIndex(i, ListView.Contain)
                return true
            }
        }
        return false
    }

    // B from Study carries the Flashcard into the Current Deck's Library. No
    // refresh here: the session queue, reveal and scroll must survive the trip.
    function openLibraryFromStudy() {
        closeDeckPicker()
        backend.libraryDeck = ""
        libraryReturnToStudy = true
        screen = "library"
        cardIndex = -1
        const id = backend.currentCardId
        if (id.length > 0) {
            if (!selectLibraryCardById(id) && backend.cardFilter.length > 0) {
                backend.setCardFilter("")
                selectLibraryCardById(id)
            }
            const selected = selectedCard()
            if (!selected || selected.id !== id)
                cardIndex = -1
        }
        keyHandler.forceActiveFocus()
    }

    function returnFromLibrary() {
        clearLibraryFilter()
        backend.libraryDeck = ""
        screen = "study"
        libraryReturnToStudy = false
        keyHandler.forceActiveFocus()
    }

    function moveCardSelection(delta) {
        const count = win.libraryCards().length
        if (count === 0)
            return
        let next = cardIndex + delta
        if (next < 0) next = count - 1
        if (next >= count) next = 0
        cardIndex = next
        cardView.positionViewAtIndex(next, ListView.Contain)
    }

    function selectedCard() {
        const list = win.libraryCards()
        if (list.length === 0 || cardIndex < 0 || cardIndex >= list.length)
            return null
        return list[cardIndex]
    }

    function editSelectedCard() {
        // Another Deck is read-only until it becomes the Current Deck.
        if (backend.libraryDeck.length > 0)
            return
        const card = selectedCard()
        if (card) openEditor(card)
    }

    function removeSelectedCard() {
        if (backend.libraryDeck.length > 0)
            return
        const card = selectedCard()
        if (card) backend.removeCard(card.id)
    }

    function openSettings() {
        closeDeckPicker()
        screen = "settings"
        keyHandler.forceActiveFocus()
    }

    function openStats() {
        statsData = backend.statsSummary()
        const forecast = backend.forecast()
        forecastDays = forecast.days || []
        forecastSlices = forecast.slices || ({})
        statsVisible = true
    }

    function hasInlineImages(html) {
        return !!html && html.indexOf("<img") >= 0
    }

    // An imported image with no media path used to survive as a literal
    // <img alt="" src=""> string. Keep real images, fall back to alt text,
    // and drop an image that carries neither.
    function sanitizeStudyHtml(html) {
        if (!html)
            return ""
        return html.replace(/<img\b[^>]*>/gi, function(tag) {
            const src = /\bsrc\s*=\s*["']([^"']*)["']/i.exec(tag)
            if (src && src[1].trim().length > 0)
                return tag
            const alt = /\balt\s*=\s*["']([^"']*)["']/i.exec(tag)
            if (!alt || alt[1].length === 0)
                return ""
            return alt[1].replace(/&/g, "&amp;").replace(/</g, "&lt;").replace(/>/g, "&gt;")
        })
    }

    function studyHtml(html, maxWidth) {
        return scaleImagesToWidth(sanitizeStudyHtml(html), maxWidth)
    }

    // Rich text sets <img> sizes from width/height attributes. Bring wide
    // pictures down to the text column width without touching the text around
    // them or the renderer that produced them.
    function scaleImagesToWidth(html, maxWidth) {
        if (!html || maxWidth <= 0)
            return html || ""
        const cache = win.imageScaleCache
        const key = maxWidth + "\u0000" + html
        if (Object.prototype.hasOwnProperty.call(cache, key))
            return cache[key]
        const imageTags = /<img\b[^>]*>/gi
        const scaled = html.replace(imageTags, function(tag) {
            const widthMatch = /\bwidth\s*=\s*["']?([0-9]*\.?[0-9]+)["']?/i.exec(tag)
            const heightMatch = /\bheight\s*=\s*["']?([0-9]*\.?[0-9]+)["']?/i.exec(tag)
            const srcMatch = /\bsrc\s*=\s*["']([^"']+)["']/i.exec(tag)
            let naturalWidth = widthMatch ? parseFloat(widthMatch[1]) : 0
            let naturalHeight = heightMatch ? parseFloat(heightMatch[1]) : 0

            if (!(naturalWidth > 0 && naturalHeight > 0)) {
                if (!srcMatch)
                    return tag
                const source = srcMatch[1]
                const url = /^[a-zA-Z][a-zA-Z0-9+.-]*:/.test(source) ? source : Qt.resolvedUrl(source)
                const probe = Qt.createQmlObject(
                            'import QtQuick 2.15; Image { asynchronous: false; source: ' + JSON.stringify(url) + ' }',
                            win.contentItem)
                if (!probe || probe.status !== Image.Ready) {
                    if (probe)
                        probe.destroy()
                    return tag
                }
                naturalWidth = probe.implicitWidth
                naturalHeight = probe.implicitHeight
                probe.destroy()
            }

            if (!(naturalWidth > 0 && naturalHeight > 0) || naturalWidth <= maxWidth)
                return tag

            const targetWidth = Math.round(maxWidth)
            const targetHeight = Math.max(1, Math.round(naturalHeight * targetWidth / naturalWidth))
            const stripped = tag.replace(/\s+(?:width|height)\s*=\s*(?:"[^"]*"|'[^']*'|[^\s>]+)/gi, "")
            const closing = stripped.slice(-2) === "/>" ? "/>" : ">"
            const body = stripped.slice(0, stripped.length - closing.length)
            const size = " width=\"" + targetWidth + "\" height=\"" + targetHeight + "\""
            return closing === "/>" ? body + size + " />" : body + size + ">"
        })
        const keys = Object.keys(cache)
        if (keys.length >= 32)
            delete cache[keys[0]]
        cache[key] = scaled
        return scaled
    }

    function resetStudyScroll() {
        const flick = flashcardViewport.contentItem
        if (flick) {
            flick.contentX = 0
            flick.contentY = 0
        }
    }

    function revealAndResetFlashcardViewport() {
        backend.reveal()
        resetStudyScroll()
    }

    function scrollStudy(direction) {
        const flick = flashcardViewport.contentItem
        if (!flick || !flashcardViewport.visible)
            return false
        const maxY = Math.max(0, flick.contentHeight - flick.height)
        const target = Math.min(maxY, Math.max(0, flick.contentY + direction * 32))
        if (Math.abs(target - flick.contentY) < 1)
            return false
        flick.contentY = target
        return true
    }

    Connections {
        target: backend
        function onCardChanged() {
            const key = backend.currentCardId + ":" + backend.showingAnswer
            if (key !== win.lastPresentedStudyState) {
                win.lastPresentedStudyState = key
                win.resetStudyScroll()
            }
        }
        function onCardsChanged() {
            win.clampCardIndex()
        }
    }

    function openEditor(card) {
        editCardId = card.id
        editQuestion.text = card.question
        editAnswer.text = card.answer
        editType.currentIndex = card.type === "cloze" ? 1 : 0
        editTags.text = card.tags
        editCardDialog.open()
    }

    function heroTitle() {
        if (backend.totalCards === 0)
            return qsTr("Start your first deck.")
        if (backend.deckScheduledDue > 0)
            return qsTr("Time to review.")
        if (backend.deckNew > 0)
            return qsTr("New cards are waiting.")
        if (backend.allScheduledDue > 0)
            return qsTr("Other decks have due cards.")
        return qsTr("All caught up.")
    }

    function heroDetail() {
        if (backend.totalCards === 0)
            return qsTr("Create a deck or import cards. Decks are plain text files, so you or your agent can edit them directly.")
        if (backend.deckScheduledDue > 0)
            return qsTr("%1 due in %2. One card at a time, Again or Good.")
                .arg(backend.deckScheduledDue).arg(backend.currentDeck)
        if (backend.deckNew === 1)
            return qsTr("One new card left today in %1.").arg(backend.currentDeck)
        if (backend.deckNew > 1)
            return qsTr("%1 new cards left today in %2.", "", backend.deckNew)
                .arg(backend.deckNew).arg(backend.currentDeck)
        const otherDue = backend.allScheduledDue - backend.deckScheduledDue
        if (otherDue > 0)
            return qsTr("%1 cards are due in other decks. Use the deck selector to switch.")
                .arg(otherDue)
        return qsTr("Nothing is due in %1. Cram a deck or import new material.").arg(backend.currentDeck)
    }

    // Both pickers read the same ordered summaries. Index lookup lives here
    // so the Current deck, the delegate and the bracket keys cannot disagree.
    function deckIndex(name) {
        const entries = backend.deckSelector
        for (let i = 0; i < entries.length; ++i) {
            if (entries[i].name === name)
                return i
        }
        return -1
    }

    function deckSummary(entry) {
        if (!entry)
            return qsTr("No deck")
        return qsTr("%1 · %2 cards · %3 due")
            .arg(entry.name).arg(entry.cards).arg(entry.due)
    }

    // The footer describes the Current Deck, so it reads that deck's card
    // count from the same summaries as the selector, not the collection total.
    function currentDeckCards() {
        const entry = backend.deckSelector[win.deckIndex(backend.currentDeck)]
        return entry ? entry.cards : 0
    }

    component ActionButton: Rectangle {
        id: control
        property string label
        property string hint
        property bool primary: false
        property bool danger: false
        property bool compact: false
        signal clicked()

        implicitWidth: buttonRow.implicitWidth + (compact ? 22 : 40)
        implicitHeight: compact ? 32 : 46
        radius: win.clampedRadius(10)
        color: primary ? theme.accent : (hover.hovered ? raised : panel)
        border.width: primary ? 0 : 1
        border.color: danger ? withAlpha(theme.red, 0.6) : win.border
        opacity: enabled ? 1 : 0.4
        activeFocusOnTab: enabled
        Accessible.role: Accessible.Button
        Accessible.name: label
        Accessible.description: hint.length > 0 ? qsTr("Shortcut %1").arg(hint) : ""
        Accessible.onPressAction: control.clicked()
        Keys.onReturnPressed: control.clicked()
        Keys.onEnterPressed: control.clicked()
        Keys.onSpacePressed: control.clicked()
        Behavior on color { ColorAnimation { duration: 90 } }

        Rectangle {
            anchors.fill: parent
            anchors.margins: -3
            radius: parent.radius + 3
            color: "transparent"
            border.width: 2
            border.color: win.withAlpha(theme.accent, 0.9)
            visible: control.activeFocus
        }

        RowLayout {
            id: buttonRow
            anchors.centerIn: parent
            spacing: 9

            Label {
                text: control.label
                color: control.primary ? win.accentInk : control.danger ? theme.red : win.text
                font.pixelSize: control.compact ? 12 : 15
                font.weight: Font.DemiBold
            }

            Rectangle {
                visible: control.hint.length > 0
                implicitWidth: hintLabel.implicitWidth + 12
                implicitHeight: 20
                radius: 4
                color: control.primary ? win.withAlpha(win.accentInk, 0.14) : raised

                Label {
                    id: hintLabel
                    anchors.centerIn: parent
                    text: control.hint
                    color: control.primary ? win.withAlpha(win.accentInk, 0.78) : win.muted
                    font.pixelSize: 11
                    font.family: "monospace"
                }
            }
        }

        HoverHandler { id: hover }

        MouseArea {
            anchors.fill: parent
            enabled: control.enabled
            cursorShape: Qt.PointingHandCursor
            onClicked: control.clicked()
        }
    }

    // Candidate deck selector. The trigger and rows are app-styled Rectangles;
    // opening never switches decks, and keys outside the state machine are
    // swallowed so no screen shortcut fires behind the popup.
    component DeckSelector: Rectangle {
        id: picker
        property string triggerObjectName: ""
        property string summaryObjectName: ""
        property string popupObjectName: ""
        property int pickerWidth: 320
        property bool open: false
        property string candidateName: backend.currentDeck
        property int naturalWidth: pickerWidth
        // The popup starts at the trigger width, grows for long names and
        // stops at 65% of the window so it still fits at minimum size.
        property int popupWidth: Math.min(naturalWidth, Math.floor(win.width * 0.65))

        FontMetrics {
            id: nameMetrics
            font.pixelSize: 14
            font.weight: Font.DemiBold
        }

        objectName: picker.triggerObjectName
        width: pickerWidth
        implicitWidth: pickerWidth
        height: 42
        implicitHeight: 42
        Layout.preferredWidth: pickerWidth
        radius: win.clampedRadius(7)
        color: listPopup.opened ? win.raised : win.panel
        border.width: 1
        border.color: listPopup.opened ? win.withAlpha(theme.accent, 0.6) : win.border

        function measurePopupWidth() {
            let widest = 0
            const entries = backend.deckSelector
            for (let i = 0; i < entries.length; ++i)
                widest = Math.max(widest, nameMetrics.advanceWidth(entries[i].name))
            // Row margins and spacing, the Current marker and the popup padding.
            naturalWidth = Math.ceil(Math.max(pickerWidth, widest + 112))
        }

        function openAtCurrent() {
            picker.candidateName = backend.currentDeck
            picker.measurePopupWidth()
            picker.open = true
            listPopup.open()
            const at = win.deckIndex(picker.candidateName)
            if (at >= 0)
                deckList.positionViewAtIndex(at, ListView.Contain)
        }

        function close() {
            picker.open = false
            picker.candidateName = backend.currentDeck
            listPopup.close()
        }

        function moveCandidate(delta) {
            const entries = backend.deckSelector
            if (!entries.length)
                return
            const at = win.deckIndex(picker.candidateName)
            const next = (at + delta + entries.length) % entries.length
            picker.candidateName = entries[next].name
            deckList.positionViewAtIndex(next, ListView.Contain)
        }

        function commit(name) {
            if (!name)
                return
            if (name !== backend.currentDeck)
                backend.selectDeck(name)
            win.closeDeckPicker()
            keyHandler.forceActiveFocus()
        }

        function handleKey(event) {
            switch (event.key) {
            case Qt.Key_BracketLeft:
                picker.moveCandidate(-1)
                break
            case Qt.Key_BracketRight:
                picker.moveCandidate(1)
                break
            case Qt.Key_Return:
            case Qt.Key_Enter:
                picker.commit(picker.candidateName)
                break
            case Qt.Key_Escape:
                win.closeDeckPicker()
                break
            }
            event.accepted = true
        }

        Connections {
            target: backend
            function onCurrentDeckChanged() {
                if (!picker.open)
                    picker.candidateName = backend.currentDeck
            }
        }

        RowLayout {
            anchors.fill: parent
            anchors.leftMargin: 12
            anchors.rightMargin: 12
            spacing: 8

            Label {
                objectName: picker.summaryObjectName
                Layout.fillWidth: true
                text: win.deckSummary(backend.deckSelector[win.deckIndex(backend.currentDeck)])
                color: win.text
                font.pixelSize: 13
                elide: Text.ElideRight
                verticalAlignment: Text.AlignVCenter
                ToolTip.text: text
                ToolTip.visible: triggerMouse.containsMouse && truncated
                ToolTip.delay: 0
            }

            Label {
                objectName: picker.triggerObjectName + "Chevron"
                text: listPopup.opened ? "▴" : "▾"
                color: win.muted
                font.pixelSize: 10
            }

            Label {
                objectName: picker.triggerObjectName + "Hint"
                text: "[ / ]"
                color: win.muted
                font.family: "monospace"
                font.pixelSize: 11
            }
        }

        MouseArea {
            id: triggerMouse
            anchors.fill: parent
            hoverEnabled: true
            cursorShape: Qt.PointingHandCursor
            onClicked: picker.openAtCurrent()
        }

        Popup {
            id: listPopup
            objectName: picker.popupObjectName
            z: 2
            x: 0
            y: picker.height + 4
            width: popupWidth
            height: 8 + deckList.height + 6 + footer.implicitHeight + 8
            padding: 0
            topPadding: 0
            bottomPadding: 0
            leftPadding: 0
            rightPadding: 0
            modal: false
            focus: false
            popupType: Popup.Item
            closePolicy: Popup.NoAutoClose
            background: Rectangle {
                color: theme.background
                radius: win.clampedRadius(10)
                border.width: 1
                border.color: win.border
            }

            onClosed: win.closeDeckPicker()

            ListView {
                id: deckList
                objectName: picker.popupObjectName + "List"
                x: 8
                y: 8
                width: popupWidth - 16
                height: 264 // five 48px rows plus four 6px gaps
                clip: true
                model: backend.deckSelector
                spacing: 6
                currentIndex: -1
                ScrollBar.vertical: ScrollBar {
                    policy: ScrollBar.AlwaysOn
                    visible: size < 0.999
                }

                function scrollToRow(name) {
                    const at = win.deckIndex(name)
                    if (at >= 0)
                        positionViewAtIndex(at, ListView.Center)
                }

                delegate: Rectangle {
                    id: deckRow
                    objectName: picker.popupObjectName + "Row" + index
                    property bool candidate: modelData.name === picker.candidateName
                    property bool current: modelData.name === backend.currentDeck
                    width: deckList.width
                    height: 48
                    radius: win.clampedRadius(7)
                    color: deckRow.candidate ? theme.accent : rowMouse.containsMouse ? win.raised : win.panel
                    border.width: deckRow.candidate ? 0 : 1
                    border.color: win.border

                    RowLayout {
                        anchors.fill: parent
                        anchors.leftMargin: 12
                        anchors.rightMargin: 12
                        spacing: 10

                        ColumnLayout {
                            Layout.fillWidth: true
                            spacing: 2

                            Label {
                                id: nameLabel
                                Layout.fillWidth: true
                                text: modelData.name
                                color: deckRow.candidate ? win.accentInk : win.text
                                font.pixelSize: 14
                                font.weight: Font.DemiBold
                                elide: Text.ElideRight
                                ToolTip.text: modelData.name
                                ToolTip.visible: rowMouse.containsMouse && truncated
                                ToolTip.delay: 0
                            }

                            Label {
                                objectName: picker.popupObjectName + "RowCounts" + index
                                Layout.fillWidth: true
                                text: qsTr("%1 cards · %2 due · %3 new")
                                      .arg(modelData.cards).arg(modelData.due).arg(modelData["new"])
                                color: deckRow.candidate ? win.withAlpha(win.accentInk, 0.75) : win.muted
                                font.pixelSize: 11
                            }
                        }

                        // The Current row is marked with a check, not a pill:
                        // the pill read like a button. Its tooltip keeps the
                        // "current" meaning discoverable, and the fixed width
                        // keeps the name column steady across rows.
                        Label {
                            objectName: picker.popupObjectName + "RowTag" + index
                            property string tagText: text
                            visible: deckRow.current
                            text: "\u2713"
                            Layout.preferredWidth: 20
                            horizontalAlignment: Text.AlignHCenter
                            color: deckRow.candidate ? win.accentInk : theme.green
                            font.pixelSize: 15
                            font.weight: Font.DemiBold
                            ToolTip.text: qsTr("Current deck")
                            ToolTip.visible: deckRow.current && rowMouse.containsMouse
                            ToolTip.delay: 0
                        }
                    }

                    MouseArea {
                        id: rowMouse
                        anchors.fill: parent
                        hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onClicked: picker.commit(modelData.name)
                    }
                }
            }

            Label {
                id: footer
                objectName: picker.popupObjectName + "Footer"
                x: 8
                y: 8 + deckList.height + 6
                width: popupWidth - 16
                horizontalAlignment: Text.AlignHCenter
                text: qsTr("[ / ] move · Enter switch · Esc cancel")
                color: win.muted
                font.pixelSize: 11
            }
        }
    }

    component LinkButton: Label {
        id: link
        signal clicked()
        opacity: enabled ? 1 : 0.4
        color: hover.hovered || activeFocus ? theme.accent : muted
        font.pixelSize: 12
        font.family: "monospace"
        font.underline: activeFocus
        activeFocusOnTab: true
        Accessible.role: Accessible.Link
        Accessible.name: text
        Accessible.onPressAction: link.clicked()
        Keys.onReturnPressed: link.clicked()
        Keys.onEnterPressed: link.clicked()
        Keys.onSpacePressed: link.clicked()

        HoverHandler { id: hover }
        MouseArea {
            anchors.fill: parent
            cursorShape: Qt.PointingHandCursor
            onClicked: link.clicked()
        }
    }

    component Stat: ColumnLayout {
        property string value
        property string label
        property color valueColor: win.text

        spacing: 2
        Label {
            text: parent.value
            color: parent.valueColor
            font.pixelSize: 30
            font.weight: Font.DemiBold
        }
        Label {
            text: parent.label
            color: win.muted
            font.pixelSize: 12
        }
    }

    component Panel: Rectangle {
        color: win.panel
        radius: win.clampedRadius(12)
        border.width: 1
        border.color: win.border
    }

    // Fields size themselves so placeholder text sits inside the box instead of
    // hugging its top edge, and every dialog field is the same height.
    component InputField: TextField {
        color: win.text
        activeFocusOnTab: true
        implicitHeight: 40
        Accessible.role: Accessible.EditableText
        Accessible.name: placeholderText.length > 0 ? placeholderText : qsTr("Text input")
        placeholderTextColor: win.muted
        selectionColor: win.withAlpha(theme.accent, 0.35)
        selectedTextColor: win.text
        font.pixelSize: 14
        leftPadding: 12
        rightPadding: 12
        topPadding: 9
        bottomPadding: 9
        verticalAlignment: TextInput.AlignVCenter
        background: Rectangle {
            color: win.raised
            radius: win.clampedRadius(7)
            border.width: 1
            border.color: parent.activeFocus ? win.withAlpha(theme.accent, 0.7) : win.border
        }
    }

    component TextBox: TextArea {
        color: win.text
        placeholderTextColor: win.muted
        selectionColor: win.withAlpha(theme.accent, 0.35)
        selectedTextColor: win.text
        font.pixelSize: 14
        implicitHeight: 84
        leftPadding: 12
        rightPadding: 12
        topPadding: 10
        bottomPadding: 10
        wrapMode: TextArea.Wrap
        background: Rectangle {
            color: win.raised
            radius: win.clampedRadius(7)
            border.width: 1
            border.color: parent.activeFocus ? win.withAlpha(theme.accent, 0.7) : win.border
        }
    }

    // The app-styled drop-down. A plain ComboBox keeps the Material look, which
    // does not match the raised fields around it, so content, indicator, popup
    // and rows are drawn in the same ink as InputField.
    component SelectField: ComboBox {
        id: select
        activeFocusOnTab: true
        implicitHeight: 40
        font.pixelSize: 14
        leftPadding: 12
        rightPadding: 34
        Accessible.role: Accessible.ComboBox
        Accessible.name: select.displayText

        contentItem: Label {
            leftPadding: select.leftPadding
            rightPadding: select.rightPadding
            text: select.displayText
            color: win.text
            font: select.font
            verticalAlignment: Text.AlignVCenter
            elide: Text.ElideRight
        }

        indicator: Label {
            x: select.width - width - 12
            y: (select.height - height) / 2
            text: "\u25BE"
            color: win.muted
            font.pixelSize: 10
        }

        background: Rectangle {
            implicitHeight: 40
            color: win.raised
            radius: win.clampedRadius(7)
            border.width: 1
            border.color: select.activeFocus ? win.withAlpha(theme.accent, 0.7) : win.border
        }

        delegate: ItemDelegate {
            id: option
            width: select.width
            implicitHeight: 34
            text: select.textRole.length > 0 ? modelData[select.textRole] : modelData
            background: Rectangle {
                color: option.highlighted ? win.withAlpha(theme.accent, 0.2) : "transparent"
            }
            contentItem: Label {
                text: option.text
                color: win.text
                font.pixelSize: 14
                leftPadding: 12
                rightPadding: 12
                verticalAlignment: Text.AlignVCenter
                elide: Text.ElideRight
            }
        }

        popup: Popup {
            y: select.height + 4
            width: select.width
            implicitHeight: contentItem.implicitHeight + 8
            padding: 4
            background: Rectangle {
                color: theme.background
                radius: win.clampedRadius(8)
                border.width: 1
                border.color: win.border
            }
            contentItem: ListView {
                clip: true
                implicitHeight: contentHeight
                model: select.popup.visible ? select.delegateModel : null
                currentIndex: select.highlightedIndex
                ScrollIndicator.vertical: ScrollIndicator { }
            }
        }
    }

    MouseArea {
        anchors.fill: parent
        enabled: (homePicker && homePicker.open) || (studyPicker && studyPicker.open)
        z: 1
        onClicked: win.closeDeckPicker()
    }

    Item {
        anchors.fill: parent

        Rectangle {
            anchors.top: parent.top
            anchors.left: parent.left
            anchors.right: parent.right
            height: 3
            color: theme.accent
        }

        Item {
            id: keyHandler
            objectName: "keyHandler"
            anchors.fill: parent
            anchors.topMargin: 3
            focus: true
            LayoutMirroring.enabled: Qt.application.layoutDirection === Qt.RightToLeft
            LayoutMirroring.childrenInherit: true

            Keys.onPressed: function(event) {
                // An open Candidate selector owns every key, before any Study
                // scroll, rating, shortcut or dialog branch can see it.
                if (studyPicker && studyPicker.open) {
                    studyPicker.handleKey(event)
                    return
                }

                // Dialogs, the Deck selector and the overlay panels own every
                // key while open. This guard must stay above undo/redo so a
                // shortcut behind an owner cannot edit the Deck.
                if (newDeckDialog.opened || newCardDialog.opened || importDialog.opened
                        || editCardDialog.opened || deleteDeckDialog.opened || studyCardDialog.opened
                        || cardPreviewDialog.opened || testDeckDialog.opened) {
                    if (event.key === Qt.Key_Escape) {
                        newDeckDialog.close()
                        newCardDialog.close()
                        importDialog.close()
                        editCardDialog.close()
                        deleteDeckDialog.close()
                        studyCardDialog.close()
                        cardPreviewDialog.close()
                        testDeckDialog.close()
                        keyHandler.forceActiveFocus()
                        event.accepted = true
                    }
                    return
                }

                if (homePicker.open) {
                    homePicker.handleKey(event)
                    return
                }

                if (helpVisible || statsVisible) {
                    // Slash opens help, so it closes it too; Stats keeps its own
                    // S and Escape because it has no slash entry point.
                    if (event.key === Qt.Key_Escape || event.key === Qt.Key_Question
                            || event.key === Qt.Key_F1 || event.key === Qt.Key_S
                            || (helpVisible && event.key === Qt.Key_Slash)) {
                        helpVisible = false
                        statsVisible = false
                        event.accepted = true
                    }
                    return
                }

                if (event.modifiers & Qt.ControlModifier) {
                    if (event.key === Qt.Key_Z) {
                        if (event.modifiers & Qt.ShiftModifier)
                            backend.redo()
                        else
                            backend.undo()
                        event.accepted = true
                    } else if (event.key === Qt.Key_Y) {
                        backend.redo()
                        event.accepted = true
                    }
                    return
                }

                // Global fallback for slash: a screen that lists the key in
                // screenShortcutKeys binds it in its own block below; every
                // other screen gets the shortcut overlay.
                if (event.key === Qt.Key_Slash && !win.screenHandlesKey(Qt.Key_Slash)) {
                    helpVisible = true
                    event.accepted = true
                    return
                }

                // Study's B case runs before the global shortcut so the
                // Library inherits the Flashcard from both Review and Cram.
                if (screen === "study" && event.key === Qt.Key_B) {
                    win.openLibraryFromStudy()
                    event.accepted = true
                    return
                }

                switch (event.key) {
                case Qt.Key_Q:
                    Qt.quit()
                    event.accepted = true
                    return
                case Qt.Key_Question:
                case Qt.Key_F1:
                    helpVisible = true
                    event.accepted = true
                    return
                case Qt.Key_S:
                    openStats()
                    event.accepted = true
                    return
                case Qt.Key_Comma:
                    if (screen === "settings") goHome()
                    else openSettings()
                    event.accepted = true
                    return
                case Qt.Key_B:
                    if (screen === "library" && libraryReturnToStudy) {
                        win.returnFromLibrary()
                    } else if (screen === "library") {
                        goHome()
                    } else {
                        win.openLibrary()
                    }
                    event.accepted = true
                    return
                case Qt.Key_N:
                    newCardDialog.open()
                    event.accepted = true
                    return
                case Qt.Key_D:
                    newDeckDialog.open()
                    event.accepted = true
                    return
                case Qt.Key_I:
                    importDialog.open()
                    event.accepted = true
                    return
                case Qt.Key_E:
                    backend.editDeckFile()
                    event.accepted = true
                    return
                case Qt.Key_Escape:
                    if (screen === "library" && backend.cardFilter.length > 0) {
                        win.clearLibraryFilter()
                    } else if (screen === "library" && libraryReturnToStudy) {
                        win.returnFromLibrary()
                    } else if (screen === "study" || screen === "library" || screen === "settings") {
                        goHome()
                    }
                    event.accepted = true
                    return
                }

                if (screen === "home") {
                    switch (event.key) {
                    case Qt.Key_BracketLeft:
                    case Qt.Key_BracketRight:
                        homePicker.openAtCurrent()
                        event.accepted = true
                        break
                    case Qt.Key_Space:
                    case Qt.Key_Return:
                    case Qt.Key_Enter:
                    case Qt.Key_R:
                        startStudy("review")
                        event.accepted = true
                        break
                    case Qt.Key_C:
                        startStudy("cram")
                        event.accepted = true
                        break
                    case Qt.Key_A:
                        win.studyAllDue()
                        event.accepted = true
                        break
                    case Qt.Key_T:
                        win.startTest()
                        event.accepted = true
                        break
                    }
                    return
                }

                if (screen === "study") {
                    switch (event.key) {
                    case Qt.Key_Space:
                    case Qt.Key_Return:
                    case Qt.Key_Enter:
                        win.revealAndResetFlashcardViewport()
                        event.accepted = true
                        break
                    case Qt.Key_Up:
                        if (!win.scrollStudy(-1))
                            win.revealAndResetFlashcardViewport()
                        event.accepted = true
                        break
                    case Qt.Key_Down:
                        if (!win.scrollStudy(1))
                            win.revealAndResetFlashcardViewport()
                        event.accepted = true
                        break
                    case Qt.Key_K:
                        win.scrollStudy(-1)
                        event.accepted = true
                        break
                    case Qt.Key_J:
                        win.scrollStudy(1)
                        event.accepted = true
                        break
                    case Qt.Key_1:
                    case Qt.Key_A:
                    case Qt.Key_Left:
                        backend.showingAnswer ? backend.rate(1) : win.revealAndResetFlashcardViewport()
                        event.accepted = true
                        break
                    case Qt.Key_2:
                    case Qt.Key_G:
                    case Qt.Key_Right:
                        backend.showingAnswer ? backend.rate(3) : win.revealAndResetFlashcardViewport()
                        event.accepted = true
                        break
                    case Qt.Key_R:
                        reviewAction()
                        event.accepted = true
                        break
                    case Qt.Key_C:
                        startStudy("cram")
                        event.accepted = true
                        break
                    case Qt.Key_M:
                        studyCardDialog.open()
                        event.accepted = true
                        break
                    case Qt.Key_BracketLeft:
                    case Qt.Key_BracketRight:
                        studyPicker.openAtCurrent()
                        event.accepted = true
                        break
                    case Qt.Key_T:
                        win.startTest()
                        event.accepted = true
                        break
                    }
                }

                if (screen === "library") {
                    switch (event.key) {
                    case Qt.Key_J:
                    case Qt.Key_Down:
                        win.moveCardSelection(1)
                        event.accepted = true
                        break
                    case Qt.Key_K:
                    case Qt.Key_Up:
                        win.moveCardSelection(-1)
                        event.accepted = true
                        break
                    case Qt.Key_Return:
                    case Qt.Key_Enter:
                        win.editSelectedCard()
                        event.accepted = true
                        break
                    case Qt.Key_Delete:
                    case Qt.Key_Backspace:
                        win.removeSelectedCard()
                        event.accepted = true
                        break
                    case Qt.Key_Slash:
                        librarySearch.forceActiveFocus()
                        event.accepted = true
                        break
                    case Qt.Key_P:
                        win.previewSelectedCard()
                        event.accepted = true
                        break
                    }
                }
            }

            ColumnLayout {
                anchors.fill: parent
                anchors.margins: 28
                spacing: 16

                StackLayout {
                    objectName: "screenStack"
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    currentIndex: win.screenIndex

                    // ---------------------------------------------------- home
                    Item {
                        ColumnLayout {
                            anchors.centerIn: parent
                            width: Math.min(parent.width, 660)
                            spacing: 24

                            RowLayout {
                                Layout.alignment: Qt.AlignHCenter
                                spacing: 12

                                Rectangle {
                                    width: 22
                                    height: 22
                                    radius: win.clampedRadius(5)
                                    color: theme.accent
                                }

                                Label {
                                    text: "omacards"
                                    color: win.text
                                    font.pixelSize: 22
                                    font.weight: Font.DemiBold
                                }

                                Label {
                                    text: qsTr("flashcards for Omarchy")
                                    color: win.muted
                                    font.pixelSize: 14
                                    Layout.alignment: Qt.AlignBaseline
                                }
                            }

                            Label {
                                Layout.fillWidth: true
                                horizontalAlignment: Text.AlignHCenter
                                text: win.heroTitle()
                                color: win.text
                                font.pixelSize: 38
                                font.weight: Font.DemiBold
                                wrapMode: Text.Wrap
                            }

                            Label {
                                Layout.fillWidth: true
                                horizontalAlignment: Text.AlignHCenter
                                text: win.heroDetail()
                                color: win.soft
                                font.pixelSize: 16
                                wrapMode: Text.Wrap
                            }

                            Panel {
                                Layout.fillWidth: true
                                implicitHeight: 112

                                RowLayout {
                                    anchors.fill: parent
                                    anchors.margins: 22
                                    spacing: 20

                                    Stat {
                                        Layout.fillWidth: true
                                        value: backend.deckScheduledDue
                                        label: qsTr("Due (this deck)")
                                        valueColor: theme.accent
                                    }

                                    Rectangle { width: 1; Layout.fillHeight: true; color: win.border }

                                    Stat {
                                        Layout.fillWidth: true
                                        value: backend.deckNew
                                        label: qsTr("New (this deck)")
                                        valueColor: theme.green
                                    }

                                    Rectangle { width: 1; Layout.fillHeight: true; color: win.border }

                                    Stat {
                                        Layout.fillWidth: true
                                        value: backend.streak
                                        label: qsTr("Day streak")
                                        valueColor: theme.yellow
                                    }
                                }
                            }

                            RowLayout {
                                Layout.alignment: Qt.AlignHCenter
                                spacing: 10

                                Label {
                                    text: qsTr("Deck")
                                    color: win.muted
                                    font.pixelSize: 13
                                }

                                DeckSelector {
                                    id: homePicker
                                    triggerObjectName: "homeDeckSelector"
                                    summaryObjectName: "homeDeckLabel"
                                    popupObjectName: "homeDeckPopup"
                                    pickerWidth: 320
                                }
                            }

                            RowLayout {
                                Layout.alignment: Qt.AlignHCenter
                                spacing: 10

                                ActionButton {
                                    objectName: "homeCreateDeckButton"
                                    primary: backend.totalCards === 0
                                    visible: backend.totalCards === 0
                                    label: qsTr("Create deck")
                                    hint: "D"
                                    onClicked: newDeckDialog.open()
                                }

                                ActionButton {
                                    objectName: "homeImportButton"
                                    visible: backend.totalCards === 0
                                    label: qsTr("Import")
                                    hint: "I"
                                    onClicked: importDialog.open()
                                }

                                ActionButton {
                                    objectName: "homeStartReviewButton"
                                    primary: backend.totalCards > 0
                                    label: backend.deckScheduledDue > 0 || backend.deckNew > 0
                                           ? qsTr("Start review") : qsTr("Review anyway")
                                    hint: "R"
                                    enabled: backend.totalCards > 0
                                    onClicked: win.startStudy("review")
                                }

                                ActionButton {
                                    objectName: "homeStudyAllDueButton"
                                    label: qsTr("Study all due")
                                    hint: "A"
                                    enabled: backend.totalCards > 0 && backend.dueCount > 0
                                    onClicked: win.studyAllDue()
                                }

                                ActionButton {
                                    objectName: "homeTestButton"
                                    label: qsTr("Test me")
                                    hint: "T"
                                    enabled: backend.totalCards > 0
                                    onClicked: win.startTest()
                                }

                                ActionButton {
                                    objectName: "homeCramButton"
                                    label: qsTr("Cram")
                                    hint: "C"
                                    enabled: backend.totalCards > 0
                                    onClicked: win.startStudy("cram")
                                }

                                ActionButton {
                                    objectName: "homeLibraryButton"
                                    label: qsTr("Library")
                                    hint: "B"
                                    onClicked: win.openLibrary()
                                }
                            }

                            RowLayout {
                                Layout.alignment: Qt.AlignHCenter
                                spacing: 16

                                Label {
                                    objectName: "homeFooterSummary"
                                    text: backend.currentDeck.length > 0
                                          ? qsTr("%1 · %2 cards").arg(backend.currentDeck)
                                                .arg(win.currentDeckCards())
                                          : qsTr("No decks yet")
                                    color: win.muted
                                    font.pixelSize: 12
                                }

                                LinkButton {
                                    objectName: "homeSettingsLink"
                                    text: qsTr("Settings (,)")
                                    onClicked: win.openSettings()
                                }
                            }
                        }
                    }

                    // --------------------------------------------------- study
                    Item {
                        ColumnLayout {
                            anchors.fill: parent
                            spacing: 16

                            RowLayout {
                                Layout.fillWidth: true
                                spacing: 12

                                ColumnLayout {
                                    spacing: 2
                                    DeckSelector {
                                        id: studyPicker
                                        triggerObjectName: "studyDeckSelector"
                                        summaryObjectName: "studyDeckLabel"
                                        popupObjectName: "studyDeckPopup"
                                        pickerWidth: 260
                                    }
                                    Label {
                                        objectName: "studyModeLabel"
                                        text: backend.mode === "cram"
                                              ? qsTr("Cram · endless, in-session boxes")
                                              : backend.mode === "test"
                                                  ? qsTr("Test · one pass, nothing scheduled")
                                                  : qsTr("Review · FSRS-5 scheduling")
                                        color: win.muted
                                        font.pixelSize: 12
                                    }
                                }

                                Item { Layout.fillWidth: true }

                                ActionButton {
                                    objectName: "studyReviewButton"
                                    compact: true
                                    label: backend.reviewButtonLabel
                                    hint: "R"
                                    primary: backend.mode === "review"
                                    onClicked: win.reviewAction()
                                }
                                ActionButton {
                                    objectName: "studyCramButton"
                                    compact: true
                                    label: qsTr("Cram")
                                    hint: "C"
                                    primary: backend.mode === "cram"
                                    onClicked: win.startStudy("cram")
                                }
                                ActionButton {
                                    objectName: "studyCardMenuButton"
                                    compact: true
                                    label: qsTr("Card")
                                    hint: "M"
                                    enabled: backend.hasCard
                                    onClicked: studyCardDialog.open()
                                }
                                ActionButton {
                                    objectName: "studyHomeButton"
                                    compact: true
                                    label: qsTr("Home")
                                    hint: "Esc"
                                    onClicked: win.goHome()
                                }
                            }

                            Panel {
                                Layout.fillWidth: true
                                Layout.fillHeight: true
                                border.color: win.withAlpha(theme.accent, 0.32)

                                ColumnLayout {
                                    anchors.fill: parent
                                    anchors.margins: 24
                                    spacing: 14

                                    Label {
                                        Layout.alignment: Qt.AlignHCenter
                                        objectName: "cramLeitnerBoxLabel"
                                        text: {
                                            if (!backend.hasCard)
                                                return backend.testFinished
                                                       ? qsTr("TEST COMPLETE") : qsTr("SESSION")
                                            if (backend.mode === "cram")
                                                return qsTr("CRAM · BOX %1 OF 5").arg(backend.currentLeitnerBox)
                                            if (backend.mode === "test")
                                                return qsTr("TEST · %1 OF %2")
                                                        .arg(backend.reviewed + 1).arg(backend.testSize)
                                            return qsTr("REVIEW · %1 DUE").arg(backend.sessionScheduledDue)
                                        }
                                        color: win.muted
                                        font.pixelSize: 12
                                        font.letterSpacing: 1.5
                                    }

                                    Item {
                                        id: studyViewportFrame
                                        Layout.fillWidth: true
                                        Layout.fillHeight: true
                                        visible: backend.hasCard

                                        ScrollView {
                                            id: flashcardViewport
                                            objectName: "flashcardViewport"
                                            anchors.fill: parent
                                            visible: backend.hasCard
                                            clip: true
                                            contentWidth: width
                                            contentHeight: studyText.implicitHeight
                                            ScrollBar.horizontal.objectName: "studyHorizontalScrollBar"
                                            ScrollBar.horizontal.policy: ScrollBar.AlwaysOff
                                            ScrollBar.vertical.objectName: "studyVerticalScrollBar"
                                            // Keyboard scrolling never hovers the bar, so an
                                            // AsNeeded bar stayed invisible and the card
                                            // appeared to move on its own.
                                            ScrollBar.vertical.policy: ScrollBar.AlwaysOn
                                            ScrollBar.vertical.visible: flashcardViewport.contentOverflows

                                            readonly property bool contentOverflows: {
                                                const flick = contentItem
                                                return !!flick && flick.contentHeight > flick.height + 1
                                            }
                                            readonly property bool canScrollUp: {
                                                const flick = contentItem
                                                return !!flick && flick.contentY > 1
                                            }
                                            readonly property bool canScrollDown: {
                                                const flick = contentItem
                                                return !!flick
                                                       && flick.contentY < flick.contentHeight - flick.height - 1
                                            }

                                            Item {
                                                width: flashcardViewport.width
                                                height: studyText.implicitHeight

                                                Column {
                                                    id: studyText
                                                    objectName: "studyTextColumn"
                                                    anchors.horizontalCenter: parent.horizontalCenter
                                                    width: Math.min(flashcardViewport.width - 96, 660)
                                                    spacing: 18

                                                    // Qt Quick places inline images at the wrong x when a
                                                    // centered rich-text line is narrower than the label: e^x
                                                    // was followed by the whole centering gap before its comma.
                                                    // A label sized to its content and left-aligned inside the
                                                    // column keeps every image next to its own punctuation.
                                                    Label {
                                                        objectName: "studyQuestionLabel"
                                                        width: Math.min(parent.width, implicitWidth)
                                                        x: (parent.width - width) / 2
                                                        horizontalAlignment: win.hasInlineImages(text) ? Text.AlignLeft
                                                                                                     : Text.AlignHCenter
                                                        wrapMode: Text.Wrap
                                                        textFormat: Text.RichText
                                                        text: win.studyHtml(backend.question, parent.width)
                                                        color: win.text
                                                        font.pixelSize: 30
                                                        font.weight: Font.DemiBold
                                                        onLinkActivated: function(link) { Qt.openUrlExternally(link) }
                                                    }

                                                    Rectangle {
                                                        objectName: "studySeparator"
                                                        width: parent.width
                                                        height: 1
                                                        color: win.border
                                                        visible: backend.showingAnswer
                                                    }

                                                    Label {
                                                        objectName: "studyAnswerLabel"
                                                        width: Math.min(parent.width, implicitWidth)
                                                        x: (parent.width - width) / 2
                                                        visible: backend.showingAnswer
                                                        horizontalAlignment: win.hasInlineImages(text) ? Text.AlignLeft
                                                                                                     : Text.AlignHCenter
                                                        wrapMode: Text.Wrap
                                                        textFormat: Text.RichText
                                                        text: win.studyHtml(backend.answer, parent.width)
                                                        color: theme.accent
                                                        font.pixelSize: 24
                                                    }
                                                }
                                            }
                                        }

                                        Rectangle {
                                            objectName: "studyTopFade"
                                            anchors.left: parent.left
                                            anchors.right: parent.right
                                            anchors.rightMargin: 14
                                            anchors.top: parent.top
                                            height: 34
                                            enabled: false
                                            visible: backend.hasCard && flashcardViewport.canScrollUp
                                            opacity: visible ? 0.9 : 0
                                            gradient: Gradient {
                                                GradientStop { position: 0.0; color: win.panel }
                                                GradientStop {
                                                    position: 1.0
                                                    color: Qt.rgba(win.panel.r, win.panel.g, win.panel.b, 0)
                                                }
                                            }
                                        }

                                        Rectangle {
                                            objectName: "studyBottomFade"
                                            anchors.left: parent.left
                                            anchors.right: parent.right
                                            anchors.rightMargin: 14
                                            anchors.bottom: parent.bottom
                                            height: 34
                                            enabled: false
                                            visible: backend.hasCard && flashcardViewport.canScrollDown
                                            opacity: visible ? 0.9 : 0
                                            gradient: Gradient {
                                                GradientStop {
                                                    position: 0.0
                                                    color: Qt.rgba(win.panel.r, win.panel.g, win.panel.b, 0)
                                                }
                                                GradientStop { position: 1.0; color: win.panel }
                                            }
                                        }

                                    }

                                    // This sits in the layout margin below the viewport,
                                    // not over the last lines of a long answer. The slot is
                                    // always reserved so showing the hint cannot resize the
                                    // card or shift the reader's place.
                                    Item {
                                        objectName: "studyEndOfScrollHintSlot"
                                        Layout.fillWidth: true
                                        Layout.preferredHeight: 16

                                        Label {
                                            objectName: "studyEndOfScrollHint"
                                            anchors.centerIn: parent
                                            text: qsTr("At end — ↑/↓ flips card")
                                            color: win.muted
                                            font.pixelSize: 12
                                            visible: backend.hasCard && backend.showingAnswer
                                                     && flashcardViewport.contentOverflows && !flashcardViewport.canScrollDown
                                            opacity: visible ? 1 : 0
                                        }
                                    }

                                    ActionButton {
                                        objectName: "studyShowAnswer"
                                        Layout.alignment: Qt.AlignHCenter
                                        visible: backend.hasCard && !backend.showingAnswer
                                        primary: true
                                        label: qsTr("Show answer")
                                        hint: "Space"
                                        onClicked: win.revealAndResetFlashcardViewport()
                                    }

                                    Label {
                                        objectName: "studyHint"
                                        Layout.fillWidth: true
                                        visible: backend.hasCard && !backend.showingAnswer
                                        horizontalAlignment: Text.AlignHCenter
                                        text: qsTr("Click the card, or press Space.")
                                        color: win.muted
                                        font.pixelSize: 12
                                    }

                                    Item {
                                        objectName: "studyEmptyMessage"
                                        Layout.fillWidth: true
                                        Layout.fillHeight: true
                                        visible: !backend.hasCard && !backend.testFinished

                                        ColumnLayout {
                                            anchors.centerIn: parent
                                            width: Math.min(parent.width - 96, 660)
                                            spacing: 18

                                            Label {
                                                Layout.fillWidth: true
                                                horizontalAlignment: Text.AlignHCenter
                                                text: qsTr("All caught up.")
                                                color: win.text
                                                font.pixelSize: 34
                                                font.weight: Font.DemiBold
                                            }
                                            Label {
                                                Layout.fillWidth: true
                                                horizontalAlignment: Text.AlignHCenter
                                                wrapMode: Text.Wrap
                                                text: backend.allDueSession
                                                      ? qsTr("Nothing is due in any deck. Add a card, import a file, or keep the material warm with cram.")
                                                      : qsTr("Nothing is waiting in this deck. Add a card, import a file, or keep the material warm with cram.")
                                                color: win.soft
                                                font.pixelSize: 15
                                            }
                                            RowLayout {
                                                Layout.alignment: Qt.AlignHCenter
                                                spacing: 10
                                                ActionButton {
                                                    objectName: "studyAddCardButton"
                                                    primary: true
                                                    label: qsTr("Add card")
                                                    hint: "N"
                                                    onClicked: newCardDialog.open()
                                                }
                                                ActionButton {
                                                    objectName: "studyImportButton"
                                                    label: qsTr("Import")
                                                    hint: "I"
                                                    onClicked: importDialog.open()
                                                }
                                                ActionButton {
                                                    // Cram stays per Deck; only the
                                                    // empty All-decks copy names it.
                                                    label: backend.allDueSession
                                                           ? qsTr("Cram %1").arg(backend.currentDeck)
                                                           : qsTr("Cram this deck")
                                                    hint: "C"
                                                    onClicked: win.startStudy("cram")
                                                }
                                                ActionButton {
                                                    label: qsTr("Back home")
                                                    hint: "Esc"
                                                    onClicked: win.goHome()
                                                }
                                            }
                                        }
                                    }

                                    // A finished Test replaces the caught-up copy
                                    // with its score and the Cards it missed.
                                    Item {
                                        objectName: "studyTestSummary"
                                        Layout.fillWidth: true
                                        Layout.fillHeight: true
                                        visible: backend.testFinished

                                        ColumnLayout {
                                            anchors.centerIn: parent
                                            width: Math.min(parent.width - 96, 660)
                                            spacing: 14

                                            Label {
                                                Layout.fillWidth: true
                                                horizontalAlignment: Text.AlignHCenter
                                                text: qsTr("Test complete")
                                                color: win.text
                                                font.pixelSize: 34
                                                font.weight: Font.DemiBold
                                            }

                                            Label {
                                                objectName: "studyTestScore"
                                                Layout.fillWidth: true
                                                horizontalAlignment: Text.AlignHCenter
                                                wrapMode: Text.Wrap
                                                text: backend.testMissed.length === 0
                                                      ? qsTr("All %1 correct.").arg(backend.testSize)
                                                      : qsTr("%1 of %2 correct · %3 to review")
                                                            .arg(backend.testCorrect).arg(backend.testSize)
                                                            .arg(backend.testMissed.length)
                                                color: win.soft
                                                font.pixelSize: 15
                                            }

                                            ScrollView {
                                                id: testMissScroll
                                                objectName: "studyTestMissedList"
                                                Layout.fillWidth: true
                                                Layout.preferredHeight: Math.min(150, testMissedColumn.implicitHeight)
                                                visible: backend.testMissed.length > 0
                                                clip: true
                                                contentWidth: width
                                                contentHeight: testMissedColumn.implicitHeight
                                                ScrollBar.vertical: ScrollBar {
                                                    policy: ScrollBar.AlwaysOn
                                                    visible: size < 0.999
                                                }

                                                ColumnLayout {
                                                    id: testMissedColumn
                                                    width: testMissScroll.width
                                                    spacing: 4

                                                    Repeater {
                                                        model: backend.testMissed

                                                        RowLayout {
                                                            Layout.fillWidth: true
                                                            spacing: 8

                                                            Label {
                                                                text: "·"
                                                                color: theme.accent
                                                                font.pixelSize: 13
                                                            }
                                                            Label {
                                                                Layout.fillWidth: true
                                                                text: modelData.displayQuestion
                                                                color: win.soft
                                                                font.pixelSize: 13
                                                                maximumLineCount: 1
                                                                elide: Text.ElideRight
                                                            }
                                                        }
                                                    }
                                                }
                                            }

                                            RowLayout {
                                                Layout.alignment: Qt.AlignHCenter
                                                spacing: 10

                                                ActionButton {
                                                    objectName: "studyTestStudyMissedButton"
                                                    primary: true
                                                    label: qsTr("Study missed")
                                                    hint: "C"
                                                    enabled: backend.testMissed.length > 0
                                                    onClicked: win.studyTestMissed()
                                                }
                                                ActionButton {
                                                    objectName: "studyTestSaveDeckButton"
                                                    label: qsTr("Missed → new deck")
                                                    enabled: backend.testMissed.length > 0
                                                    onClicked: testDeckDialog.open()
                                                }
                                                ActionButton {
                                                    objectName: "studyTestRetestButton"
                                                    label: qsTr("Test again")
                                                    hint: "T"
                                                    onClicked: win.startTest()
                                                }
                                                ActionButton {
                                                    label: qsTr("Back home")
                                                    hint: "Esc"
                                                    onClicked: win.goHome()
                                                }
                                            }
                                        }
                                    }
                                }

                                MouseArea {
                                    objectName: "studyClickArea"
                                    anchors.fill: parent
                                    enabled: backend.hasCard
                                    onClicked: win.revealAndResetFlashcardViewport()
                                    z: -1
                                }
                            }

                            RowLayout {
                                Layout.fillWidth: true
                                spacing: 12

                                ActionButton {
                                    objectName: "studyAgainButton"
                                    danger: true
                                    label: backend.mode === "test" ? qsTr("Missed") : qsTr("Again")
                                    hint: "1"
                                    enabled: backend.hasCard && backend.showingAnswer
                                    onClicked: { backend.rate(1); keyHandler.forceActiveFocus() }
                                }

                                ActionButton {
                                    objectName: "studyGoodButton"
                                    primary: true
                                    label: backend.mode === "test" ? qsTr("Got it") : qsTr("Good")
                                    hint: "2"
                                    enabled: backend.hasCard && backend.showingAnswer
                                    onClicked: { backend.rate(3); keyHandler.forceActiveFocus() }
                                }

                                Item { Layout.fillWidth: true }

                                Label {
                                    objectName: "reviewGoodLabel"
                                    text: qsTr("%1 reviewed · %2 Good").arg(backend.reviewed).arg(backend.good)
                                    color: win.muted
                                    font.pixelSize: 12
                                }
                            }
                        }
                    }

                    // ------------------------------------------------- library
                    Item {
                        ColumnLayout {
                            anchors.fill: parent
                            spacing: 14

                            RowLayout {
                                Layout.fillWidth: true
                                spacing: 10

                                ColumnLayout {
                                    spacing: 2
                                    Label {
                                        text: qsTr("Library")
                                        color: win.text
                                        font.pixelSize: 26
                                        font.weight: Font.DemiBold
                                    }
                                    Label {
                                        text: qsTr("%1 decks · %2 cards · plain-text files")
                                              .arg(backend.deckList.length).arg(backend.totalCards)
                                        color: win.muted
                                        font.pixelSize: 12
                                    }
                                }

                                Item { Layout.fillWidth: true }

                                ActionButton {
                                    compact: true
                                    label: qsTr("New deck")
                                    hint: "D"
                                    onClicked: newDeckDialog.open()
                                }
                                ActionButton {
                                    compact: true
                                    label: qsTr("Import")
                                    hint: "I"
                                    onClicked: importDialog.open()
                                }
                                LinkButton {
                                    objectName: "libraryUndoButton"
                                    visible: backend.canUndo
                                    text: qsTr("Undo")
                                    onClicked: backend.undo()
                                }
                                ActionButton {
                                    compact: true
                                    label: qsTr("Home")
                                    hint: "Esc"
                                    onClicked: win.goHome()
                                }
                            }

                            RowLayout {
                                Layout.fillWidth: true
                                Layout.fillHeight: true
                                spacing: 14

                                Panel {
                                    Layout.preferredWidth: 250
                                    Layout.fillHeight: true

                                    ColumnLayout {
                                        anchors.fill: parent
                                        anchors.margins: 14
                                        spacing: 8

                                        Label {
                                            text: qsTr("DECKS")
                                            color: win.muted
                                            font.pixelSize: 11
                                            font.letterSpacing: 1.2
                                        }

                                        ListView {
                                            id: deckList
                                            objectName: "libraryDeckList"
                                            Layout.fillWidth: true
                                            Layout.fillHeight: true
                                            clip: true
                                            spacing: 6
                                            model: backend.deckList
                                            activeFocusOnTab: true
                                            currentIndex: Math.max(0, win.libraryDeckIndex(win.libraryDeckName()))
                                            Accessible.role: Accessible.List
                                            Accessible.name: qsTr("Decks")
                                            Keys.onDownPressed: function(event) {
                                                if (currentIndex < count - 1)
                                                    currentIndex += 1
                                                event.accepted = true
                                            }
                                            Keys.onUpPressed: function(event) {
                                                if (currentIndex > 0)
                                                    currentIndex -= 1
                                                event.accepted = true
                                            }
                                            Keys.onReturnPressed: {
                                                if (currentIndex >= 0 && currentIndex < backend.deckList.length)
                                                    win.requestDeckSwitch(backend.deckList[currentIndex].name)
                                            }
                                            Keys.onEnterPressed: {
                                                if (currentIndex >= 0 && currentIndex < backend.deckList.length)
                                                    win.requestDeckSwitch(backend.deckList[currentIndex].name)
                                            }
                                            ScrollBar.vertical: ScrollBar {
                    policy: ScrollBar.AlwaysOn
                    visible: size < 0.999
                }

                                            delegate: Rectangle {
                                                id: deckRow
                                                required property var modelData
                                                required property int index
                                                width: ListView.view.width
                                                height: 58
                                                radius: win.clampedRadius(8)
                                                color: modelData.isCurrent
                                                       ? win.withAlpha(theme.accent, 0.14)
                                                       : hover.hovered ? win.raised : "transparent"
                                                border.width: modelData.isCurrent
                                                              || (deckList.activeFocus && deckList.currentIndex === index) ? 1 : 0
                                                border.color: modelData.isCurrent ? win.withAlpha(theme.accent, 0.5)
                                                                                  : theme.accent

                                                Rectangle {
                                                    anchors.left: parent.left
                                                    anchors.top: parent.top
                                                    anchors.bottom: parent.bottom
                                                    width: 3
                                                    radius: 2
                                                    visible: modelData.isCurrent
                                                    color: theme.accent
                                                }

                                                ColumnLayout {
                                                    anchors.fill: parent
                                                    anchors.leftMargin: 14
                                                    anchors.rightMargin: 10
                                                    spacing: 2

                                                    RowLayout {
                                                        Layout.fillWidth: true
                                                        spacing: 6

                                                        Label {
                                                            Layout.fillWidth: true
                                                            text: modelData.name
                                                            color: win.text
                                                            font.pixelSize: 14
                                                            font.weight: Font.DemiBold
                                                            elide: Text.ElideRight
                                                        }

                                                        // The Current Deck carries the same check
                                                        // as the Deck selector, not a pill.
                                                        Label {
                                                            objectName: "libraryDeckCurrentMark" + index
                                                            visible: modelData.isCurrent
                                                            text: "\u2713"
                                                            color: theme.green
                                                            font.pixelSize: 14
                                                            font.weight: Font.DemiBold
                                                            ToolTip.text: qsTr("Current deck")
                                                            ToolTip.visible: modelData.isCurrent && hover.hovered
                                                            ToolTip.delay: 0
                                                        }
                                                    }
                                                    Label {
                                                        Layout.fillWidth: true
                                                        text: modelData.cards + (modelData.cards === 1 ? qsTr(" card") : qsTr(" cards"))
                                                              + " · " + modelData.due + qsTr(" due")
                                                              + (modelData["new"] > 0 ? " · " + modelData["new"] + qsTr(" new") : "")
                                                        color: win.muted
                                                        font.pixelSize: 11
                                                        elide: Text.ElideRight
                                                    }
                                                }

                                                HoverHandler { id: hover }

                                                // A click only browses this Deck: its Cards
                                                // show on the right while the Current Deck,
                                                // and its scheduling, stay untouched.
                                                MouseArea {
                                                    anchors.fill: parent
                                                    cursorShape: Qt.PointingHandCursor
                                                    onClicked: win.browseDeck(deckRow.modelData.name)
                                                }
                                            }
                                        }
                                    }
                                }

                                Panel {
                                    Layout.fillWidth: true
                                    Layout.fillHeight: true

                                    ColumnLayout {
                                        anchors.fill: parent
                                        anchors.margins: 16
                                        spacing: 10

                                        RowLayout {
                                            Layout.fillWidth: true
                                            spacing: 10

                                            ColumnLayout {
                                                Layout.fillWidth: true
                                                spacing: 2
                                                Label {
                                                    objectName: "libraryDeckLabel"
                                                    Layout.fillWidth: true
                                                    text: win.libraryDeckName().length > 0
                                                          ? win.libraryDeckName() : qsTr("No deck selected")
                                                    color: win.text
                                                    font.pixelSize: 20
                                                    font.weight: Font.DemiBold
                                                    elide: Text.ElideRight
                                                }
                                                Label {
                                                    objectName: "libraryDeckCounts"
                                                    Layout.fillWidth: true
                                                    // Scheduled counts the whole Deck;
                                                    // the card count follows the search.
                                                    text: {
                                                        const cards = win.libraryCards().length
                                                        const cardText = cards + (cards === 1 ? qsTr(" card") : qsTr(" cards"))
                                                        if (backend.libraryDeck.length > 0)
                                                            return cardText + " · " + qsTr("viewing · read-only")
                                                        return cardText + " · " + backend.deckScheduledDue + qsTr(" due")
                                                               + " · " + backend.deckScheduled + qsTr(" scheduled")
                                                    }
                                                    color: win.muted
                                                    font.pixelSize: 12
                                                }
                                            }

                                            ActionButton {
                                                objectName: "librarySwitchDeckButton"
                                                compact: true
                                                primary: true
                                                visible: backend.libraryDeck.length > 0
                                                label: qsTr("Switch to this deck")
                                                onClicked: win.switchToBrowsedDeck()
                                            }

                                            ActionButton {
                                                objectName: "libraryNewCardButton"
                                                compact: true
                                                label: qsTr("New card", "library action")
                                                hint: "N"
                                                enabled: backend.currentDeck.length > 0
                                                onClicked: newCardDialog.open()
                                            }
                                            ActionButton {
                                                objectName: "libraryCreateDeckButton"
                                                compact: true
                                                visible: backend.decks.length === 0
                                                label: qsTr("Create deck", "library action")
                                                hint: "D"
                                                onClicked: newDeckDialog.open()
                                            }
                                            ActionButton {
                                                objectName: "libraryImportButton"
                                                compact: true
                                                label: qsTr("Import", "library action")
                                                hint: "I"
                                                onClicked: importDialog.open()
                                            }
                                            ActionButton {
                                                objectName: "libraryUnsuspendButton"
                                                compact: true
                                                visible: backend.deckSuspended > 0
                                                label: qsTr("Unsuspend %1").arg(backend.deckSuspended)
                                                onClicked: backend.unsuspendAllCards()
                                            }
                                            ActionButton {
                                                compact: true
                                                danger: true
                                                visible: backend.currentDeck.length > 0
                                                label: qsTr("Delete deck")
                                                onClicked: {
                                                    win.pendingDeck = backend.currentDeck
                                                    deleteDeckDialog.open()
                                                }
                                            }
                                        }

                                        RowLayout {
                                            Layout.fillWidth: true
                                            spacing: 10

                                            InputField {
                                                id: librarySearch
                                                objectName: "librarySearch"
                                                Layout.fillWidth: true
                                                placeholderText: qsTr("Search questions, answers and tags")
                                                text: backend.cardFilter
                                                onTextChanged: {
                                                    backend.cardFilter = text
                                                    win.cardIndex = 0
                                                }
                                                onAccepted: keyHandler.forceActiveFocus()
                                                Keys.onEscapePressed: function(event) {
                                                    if (text.length > 0) {
                                                        text = ""
                                                    } else if (libraryReturnToStudy) {
                                                        win.returnFromLibrary()
                                                    } else {
                                                        win.goHome()
                                                    }
                                                    event.accepted = true
                                                }
                                            }

                                            Label {
                                                objectName: "libraryMatchCount"
                                                visible: backend.cardFilter.length > 0
                                                text: win.libraryCards().length === 1
                                                      ? qsTr("1 match")
                                                      : qsTr("%1 matches").arg(win.libraryCards().length)
                                                color: win.muted
                                                font.pixelSize: 11
                                            }

                                            LinkButton {
                                                objectName: "libraryClearSearch"
                                                visible: backend.cardFilter.length > 0
                                                text: qsTr("Clear")
                                                onClicked: {
                                                    librarySearch.text = ""
                                                    librarySearch.forceActiveFocus()
                                                }
                                            }
                                        }

                                        Label {
                                            Layout.fillWidth: true
                                            visible: win.libraryCards().length === 0
                                            wrapMode: Text.WordWrap
                                            text: backend.cardFilter.length > 0
                                                  ? qsTr("No cards match “%1”.").arg(backend.cardFilter)
                                                  : backend.libraryDeck.length > 0
                                                      ? qsTr("This deck has no cards.")
                                                      : qsTr("No cards yet. Press N to add one, or I to import.")
                                            color: win.muted
                                            font.pixelSize: 12
                                        }

                                        ListView {
                                            id: cardView
                                            objectName: "libraryCardList"
                                            Layout.fillWidth: true
                                            Layout.fillHeight: true
                                            clip: true
                                            spacing: 6
                                            model: backend.libraryCardList
                                            Accessible.role: Accessible.List
                                            Accessible.name: qsTr("Cards")
                                            ScrollBar.vertical: ScrollBar {
                    policy: ScrollBar.AlwaysOn
                    visible: size < 0.999
                }
                                            currentIndex: win.cardIndex

                                            delegate: Rectangle {
                                                id: cardRow
                                                required property var modelData
                                                required property int index
                                                width: ListView.view.width
                                                height: 52
                                                radius: win.clampedRadius(8)
                                                color: cardRow.ListView.isCurrentItem
                                                       ? win.withAlpha(theme.accent, 0.16)
                                                       : hover.hovered ? win.raised : win.withAlpha(win.raised, 0.45)
                                                border.width: cardRow.ListView.isCurrentItem ? 1 : 0
                                                border.color: win.withAlpha(theme.accent, 0.6)

                                                Rectangle {
                                                    width: 3
                                                    height: parent.height - 16
                                                    anchors.verticalCenter: parent.verticalCenter
                                                    anchors.left: parent.left
                                                    radius: 2
                                                    color: modelData.isDue ? theme.accent : win.border
                                                }

                                                RowLayout {
                                                    anchors.fill: parent
                                                    anchors.leftMargin: 14
                                                    anchors.rightMargin: 8
                                                    spacing: 10

                                                    ColumnLayout {
                                                        Layout.fillWidth: true
                                                        spacing: 2

                                                        Label {
                                                            Layout.fillWidth: true
                                                            text: modelData.displayQuestion
                                                            color: win.text
                                                            font.pixelSize: 13
                                                            maximumLineCount: 1
                                                            elide: Text.ElideRight
                                                        }
                                                        Label {
                                                            Layout.fillWidth: true
                                                            text: (modelData.tags.length > 0 ? modelData.tags + " · " : "")
                                                                  + modelData.dueText
                                                            color: modelData.isDue ? theme.accent : win.muted
                                                            font.pixelSize: 11
                                                            elide: Text.ElideRight
                                                        }
                                                    }

                                                    LinkButton {
                                                        objectName: "libraryPreviewCard" + index
                                                        text: qsTr("Preview")
                                                        onClicked: win.previewCard(cardRow.modelData)
                                                    }
                                                    LinkButton {
                                                        text: qsTr("Edit")
                                                        enabled: backend.libraryDeck.length === 0
                                                        onClicked: win.openEditor(cardRow.modelData)
                                                    }
                                                    LinkButton {
                                                        text: qsTr("Delete")
                                                        enabled: backend.libraryDeck.length === 0
                                                        color: hover.hovered ? theme.red : win.muted
                                                        onClicked: backend.removeCard(cardRow.modelData.id)
                                                    }
                                                }

                                                HoverHandler { id: hover }

                                                MouseArea {
                                                    anchors.fill: parent
                                                    z: -1
                                                    cursorShape: Qt.PointingHandCursor
                                                    onClicked: {
                                                        win.cardIndex = cardRow.index
                                                        keyHandler.forceActiveFocus()
                                                    }
                                                }
                                            }
                                        }

                                        RowLayout {
                                            Layout.fillWidth: true
                                            Label {
                                                text: backend.libraryDeck.length > 0
                                                      ? qsTr("P preview · J/K move · read-only until you switch")
                                                      : qsTr("J/K move · P preview · Enter edit · Del delete · / search · Ctrl+Z undo")
                                                color: win.muted
                                                font.pixelSize: 11
                                            }
                                            Item { Layout.fillWidth: true }
                                            LinkButton {
                                                text: qsTr("Edit deck file")
                                                onClicked: backend.editDeckFile()
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }

                    // ------------------------------------------------ settings
                    Item {
                        ScrollView {
                            id: settingsScrollView
                            objectName: "settingsScrollView"
                            anchors.fill: parent
                            clip: true
                            ScrollBar.horizontal.policy: ScrollBar.AlwaysOff
                            ScrollBar.vertical: ScrollBar {
                                policy: ScrollBar.AlwaysOn
                                visible: size < 0.999
                            }

                            ColumnLayout {
                                objectName: "settingsColumn"
                                width: Math.min(parent.width, 560)
                                x: Math.max(0, (parent.width - width) / 2)
                                spacing: 14

                            Label {
                                text: qsTr("Settings")
                                color: win.text
                                font.pixelSize: 26
                                font.weight: Font.DemiBold
                            }

                            Label {
                                Layout.fillWidth: true
                                wrapMode: Text.Wrap
                                text: qsTr("Changes are saved immediately and apply from now on.")
                                color: win.muted
                                font.pixelSize: 12
                            }

                            Label {
                                objectName: "settingsScrollHint"
                                visible: settingsScrollView.contentHeight > settingsScrollView.height + 1
                                text: qsTr("Scroll for all settings")
                                color: win.muted
                                font.pixelSize: 11
                            }

                            Panel {
                                objectName: "settingsNewCardAllowancePanel"
                                Layout.fillWidth: true
                                implicitHeight: allowanceRow.implicitHeight + 32

                                RowLayout {
                                    id: allowanceRow
                                    anchors.fill: parent
                                    anchors.margins: 16
                                    spacing: 12

                                    ColumnLayout {
                                        Layout.fillWidth: true
                                        Layout.minimumWidth: 0
                                        spacing: 2
                                        Label {
                                            objectName: "settingsNewCardAllowanceTitle"
                                            Layout.fillWidth: true
                                            text: qsTr("New-card allowance")
                                            color: win.text
                                            font.pixelSize: 14
                                            wrapMode: Text.Wrap
                                        }
                                        Label {
                                            objectName: "settingsNewCardAllowanceDescription"
                                            Layout.fillWidth: true
                                            Layout.minimumWidth: 0
                                            text: qsTr("Keeps a large import manageable. 0 means review only.")
                                            color: win.muted
                                            font.pixelSize: 11
                                            wrapMode: Text.Wrap
                                        }
                                    }

                                    ActionButton {
                                        objectName: "settingsNewCardAllowanceMinus"
                                        compact: true
                                        label: "−"
                                        implicitWidth: 38
                                        Layout.minimumWidth: 38
                                        Layout.maximumWidth: 38
                                        onClicked: backend.setNewCardAllowance(
                                                       Math.max(backend.minNewCardAllowance,
                                                                backend.newCardAllowance - 1))
                                    }

                                    Label {
                                        objectName: "settingsNewCardAllowanceValue"
                                        text: backend.newCardAllowance
                                        color: win.text
                                        font.pixelSize: 17
                                        font.family: "monospace"
                                        Layout.preferredWidth: 34
                                        Layout.minimumWidth: 34
                                        Layout.maximumWidth: 34
                                        horizontalAlignment: Text.AlignHCenter
                                    }

                                    ActionButton {
                                        objectName: "settingsNewCardAllowancePlus"
                                        compact: true
                                        label: "+"
                                        implicitWidth: 38
                                        Layout.minimumWidth: 38
                                        Layout.maximumWidth: 38
                                        onClicked: backend.setNewCardAllowance(
                                                       Math.min(backend.maxNewCardAllowance,
                                                                backend.newCardAllowance + 1))
                                    }
                                }
                            }

                            Panel {
                                objectName: "settingsDayStartHourPanel"
                                Layout.fillWidth: true
                                implicitHeight: dayRow.implicitHeight + 32

                                RowLayout {
                                    id: dayRow
                                    anchors.fill: parent
                                    anchors.margins: 16
                                    spacing: 12

                                    ColumnLayout {
                                        Layout.fillWidth: true
                                        Layout.minimumWidth: 0
                                        spacing: 2
                                        Label {
                                            objectName: "settingsDayStartHourTitle"
                                            Layout.fillWidth: true
                                            text: qsTr("Day-start hour")
                                            color: win.text
                                            font.pixelSize: 14
                                            wrapMode: Text.Wrap
                                        }
                                        Label {
                                            objectName: "settingsDayStartHourDescription"
                                            Layout.fillWidth: true
                                            Layout.minimumWidth: 0
                                            text: qsTr("Cards due today unlock at this time, not at midnight.")
                                            color: win.muted
                                            font.pixelSize: 11
                                            wrapMode: Text.Wrap
                                        }
                                    }

                                    ActionButton {
                                        objectName: "settingsDayStartHourMinus"
                                        compact: true
                                        label: "−"
                                        implicitWidth: 38
                                        Layout.minimumWidth: 38
                                        Layout.maximumWidth: 38
                                        onClicked: backend.setDayStartHour(
                                                       backend.dayStartHour === backend.minDayStartHour
                                                       ? backend.maxDayStartHour : backend.dayStartHour - 1)
                                    }

                                    Label {
                                        objectName: "settingsDayStartHourValue"
                                        text: ("0" + backend.dayStartHour).slice(-2) + ":00"
                                        color: win.text
                                        font.pixelSize: 17
                                        font.family: "monospace"
                                        Layout.preferredWidth: 46
                                        Layout.minimumWidth: 46
                                        Layout.maximumWidth: 46
                                        horizontalAlignment: Text.AlignHCenter
                                    }

                                    ActionButton {
                                        objectName: "settingsDayStartHourPlus"
                                        compact: true
                                        label: "+"
                                        implicitWidth: 38
                                        Layout.minimumWidth: 38
                                        Layout.maximumWidth: 38
                                        onClicked: backend.setDayStartHour(
                                                       backend.dayStartHour === backend.maxDayStartHour
                                                       ? backend.minDayStartHour : backend.dayStartHour + 1)
                                    }
                                }
                            }

                            Panel {
                                objectName: "settingsRetentionPanel"
                                Layout.fillWidth: true
                                implicitHeight: retentionColumn.implicitHeight + 32

                                ColumnLayout {
                                    id: retentionColumn
                                    anchors.fill: parent
                                    anchors.margins: 16
                                    spacing: 6

                                    RowLayout {
                                        Layout.fillWidth: true
                                        Label {
                                            objectName: "settingsRetentionTitle"
                                            Layout.fillWidth: true
                                            Layout.minimumWidth: 0
                                            text: qsTr("Desired retention")
                                            color: win.text
                                            font.pixelSize: 14
                                            wrapMode: Text.Wrap
                                        }
                                        Label {
                                            id: retentionValue
                                            objectName: "settingsRetentionValue"
                                            Layout.minimumWidth: retentionValue.implicitWidth
                                            text: Math.round(retentionSlider.value * 100) + "%"
                                            color: theme.accent
                                            font.pixelSize: 14
                                            font.weight: Font.DemiBold
                                        }
                                    }

                                    Slider {
                                        id: retentionSlider
                                        objectName: "settingsRetentionSlider"
                                        Layout.fillWidth: true
                                        Layout.minimumWidth: 0
                                        from: backend.minDesiredRetention
                                        to: backend.maxDesiredRetention
                                        stepSize: 0.01
                                        snapMode: Slider.SnapAlways
                                        value: backend.desiredRetention
                                        onMoved: backend.setDesiredRetention(value)
                                    }

                                    Label {
                                        objectName: "settingsRetentionDescription"
                                        Layout.fillWidth: true
                                        Layout.minimumWidth: 0
                                        text: qsTr("Higher retention shortens intervals and means more reviews.")
                                        color: win.muted
                                        font.pixelSize: 11
                                        wrapMode: Text.Wrap
                                    }
                                }
                            }

                            Panel {
                                objectName: "settingsMathPanel"
                                Layout.fillWidth: true
                                implicitHeight: mathRow.implicitHeight + 32

                                RowLayout {
                                    id: mathRow
                                    anchors.fill: parent
                                    anchors.margins: 16
                                    spacing: 12

                                    ColumnLayout {
                                        Layout.fillWidth: true
                                        Layout.minimumWidth: 0
                                        spacing: 2
                                        Label {
                                            objectName: "settingsMathTitle"
                                            Layout.fillWidth: true
                                            text: qsTr("Math")
                                            color: win.text
                                            font.pixelSize: 14
                                            wrapMode: Text.Wrap
                                        }
                                        Label {
                                            objectName: "settingsMathDescription"
                                            Layout.fillWidth: true
                                            Layout.minimumWidth: 0
                                            text: qsTr("Cached under ~/.cache/omacards/math")
                                            color: win.muted
                                            font.pixelSize: 11
                                            wrapMode: Text.Wrap
                                        }
                                    }

                                    Label {
                                        id: mathEngine
                                        objectName: "settingsMathEngine"
                                        Layout.minimumWidth: mathEngine.implicitWidth
                                        text: backend.mathEngine
                                        color: win.muted
                                        font.pixelSize: 12
                                    }
                                }
                            }

                            Panel {
                                objectName: "settingsDeckFilesPanel"
                                Layout.fillWidth: true
                                implicitHeight: deckRow.implicitHeight + 32

                                RowLayout {
                                    id: deckRow
                                    anchors.fill: parent
                                    anchors.margins: 16
                                    spacing: 12

                                    ColumnLayout {
                                        Layout.fillWidth: true
                                        Layout.minimumWidth: 0
                                        spacing: 2
                                        Label {
                                            objectName: "settingsDeckFilesTitle"
                                            Layout.fillWidth: true
                                            text: qsTr("Deck files")
                                            color: win.text
                                            font.pixelSize: 14
                                            wrapMode: Text.Wrap
                                        }
                                        Label {
                                            objectName: "settingsDeckFilesPath"
                                            Layout.fillWidth: true
                                            Layout.minimumWidth: 0
                                            text: backend.decksDirectory
                                            color: win.muted
                                            font.pixelSize: 11
                                            elide: Text.ElideMiddle
                                        }
                                    }

                                    ActionButton {
                                        id: deckEditButton
                                        objectName: "settingsDeckFilesEditButton"
                                        compact: true
                                        label: qsTr("Edit file")
                                        hint: "E"
                                        Layout.minimumWidth: deckEditButton.implicitWidth
                                        Layout.maximumWidth: deckEditButton.implicitWidth
                                        onClicked: backend.editDeckFile()
                                    }
                                }
                            }

                            RowLayout {
                                Layout.fillWidth: true
                                Layout.topMargin: 4
                                Layout.bottomMargin: 8
                                spacing: 10

                                ActionButton {
                                    objectName: "settingsBack"
                                    label: qsTr("Back")
                                    hint: "Esc"
                                    onClicked: win.goHome()
                                }

                                Item { Layout.fillWidth: true }
                            }
                            }
                        }
                    }
                }

                RowLayout {
                    Layout.fillWidth: true
                    spacing: 10

                    Rectangle {
                        objectName: "studyFooterDot"
                        width: 8
                        height: 8
                        radius: 4
                        color: backend.totalCards > 0 ? theme.green : win.muted
                    }

                    Label {
                        objectName: "studyStatusLabel"
                        visible: win.screen !== "study" || !win.cramDistributionVisible
                        text: win.screen === "study"
                              ? backend.status
                              : backend.currentDeck.length > 0
                                  ? qsTr("%1 · %2 cards").arg(backend.currentDeck).arg(win.currentDeckCards())
                                  : qsTr("No decks yet")
                        color: win.soft
                        font.pixelSize: 12
                        elide: Text.ElideRight
                        Layout.maximumWidth: 460
                    }

                    Row {
                        id: boxDistributionDisplay
                        objectName: "boxDistributionDisplay"
                        visible: win.screen === "study" && win.cramDistributionVisible
                        spacing: 10

                        Label {
                            objectName: "boxDistributionCount1"
                            text: qsTr("Box 1: %1").arg(backend.boxDistribution[0] || 0)
                            color: backend.currentLeitnerBox === 1 ? theme.green : win.muted
                            font.pixelSize: 11
                        }
                        Label {
                            objectName: "boxDistributionCount2"
                            text: qsTr("Box 2: %1").arg(backend.boxDistribution[1] || 0)
                            color: backend.currentLeitnerBox === 2 ? theme.green : win.muted
                            font.pixelSize: 11
                        }
                        Label {
                            objectName: "boxDistributionCount3"
                            text: qsTr("Box 3: %1").arg(backend.boxDistribution[2] || 0)
                            color: backend.currentLeitnerBox === 3 ? theme.green : win.muted
                            font.pixelSize: 11
                        }
                        Label {
                            objectName: "boxDistributionCount4"
                            text: qsTr("Box 4: %1").arg(backend.boxDistribution[3] || 0)
                            color: backend.currentLeitnerBox === 4 ? theme.green : win.muted
                            font.pixelSize: 11
                        }
                        Label {
                            objectName: "boxDistributionCount5"
                            text: qsTr("Box 5: %1").arg(backend.boxDistribution[4] || 0)
                            color: backend.currentLeitnerBox === 5 ? theme.green : win.muted
                            font.pixelSize: 11
                        }
                        Label {
                            objectName: "cramNextInLabel"
                            text: qsTr("next in %1 cards").arg(backend.cramNextInCards)
                            color: win.muted
                            font.pixelSize: 11
                        }
                    }

                    Item { Layout.fillWidth: true }

                    LinkButton {
                        text: qsTr("? help")
                        onClicked: win.helpVisible = !win.helpVisible
                    }
                }
            }
        }
    }

    // ------------------------------------------------------------ overlays
    Rectangle {
        anchors.fill: parent
        visible: win.helpVisible
        color: win.withAlpha(theme.background, 0.88)

        MouseArea {
            anchors.fill: parent
            onClicked: win.helpVisible = false
        }

        Rectangle {
            objectName: "helpPanel"
            anchors.centerIn: parent
            width: Math.min(parent.width - 80, 540)
            height: Math.min(parent.height - 40, helpColumn.implicitHeight + 96)
            radius: win.clampedRadius(12)
            color: win.panel
            border.width: 1
            border.color: win.withAlpha(theme.accent, 0.5)

            ColumnLayout {
                anchors.fill: parent
                anchors.margins: 24
                spacing: 10

                RowLayout {
                    Layout.fillWidth: true

                    Label {
                        text: qsTr("Keyboard")
                        color: win.text
                        font.pixelSize: 19
                        font.weight: Font.DemiBold
                    }

                    Item { Layout.fillWidth: true }

                    LinkButton {
                        objectName: "helpCloseButton"
                        text: qsTr("Close (Esc)")
                        onClicked: win.helpVisible = false
                    }
                }

                ScrollView {
                    id: helpScroll
                    objectName: "helpScroll"
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    clip: true
                    contentWidth: width
                    contentHeight: helpColumn.implicitHeight

                    ColumnLayout {
                        id: helpColumn
                        width: helpScroll.width
                        spacing: 12

                        Repeater {
                            model: [
                                { keys: "Space", action: qsTr("Start review, Reveal the Flashcard, or continue") },
                                { keys: "↑ / ↓", action: qsTr("Scroll a long card, or Reveal at the end") },
                                { keys: "1 / A / ←", action: qsTr("Again; Missed during a Test") },
                                { keys: "2 / G / →", action: qsTr("Good; Got it during a Test") },
                                { keys: "R / C", action: qsTr("Review or cram mode") },
                                {
                                    keys: "A",
                                    action: qsTr("From Home, study every deck's due cards"),
                                    objectName: "helpStudyAllDueRow"
                                },
                                {
                                    keys: "T",
                                    action: qsTr("From Home or Study, test the Current Deck once without scheduling anything; the summary can cram or save what you missed"),
                                    objectName: "helpTestRow"
                                },
                                {
                                    keys: "[ / ]",
                                    action: qsTr("Open the Deck selector on Home or in the Study header, move the Candidate deck, commit with Enter or cancel with Escape"),
                                    objectName: "helpDeckSelectorKeysRow"
                                },
                                {
                                    keys: "",
                                    action: qsTr("Deck selector on Home or in the Study header: click to open, [ / ] moves the Candidate deck, Enter commits, Escape cancels"),
                                    objectName: "helpDeckSelectorRow"
                                },
                                {
                                    keys: "B",
                                    action: qsTr("Open the library; from Study it opens the Current Deck on the Flashcard, and B or Escape returns to Study"),
                                    objectName: "helpBrowseLibraryRow"
                                },
                                { keys: "J / K", action: qsTr("Scroll a long card, or move the library selection") },
                                { keys: "M", action: qsTr("Open card actions in Study to pause, suspend or delete the current card") },
                                { keys: "Enter", action: qsTr("Edit the selected card in the library") },
                                { keys: "Del", action: qsTr("Delete the selected card in the library") },
                                { keys: "/", action: qsTr("Focus library search; on every other screen it opens this overlay") },
                                { keys: "P", action: qsTr("Preview the selected card in the library") },
                                { keys: "S", action: qsTr("Stats for today and this session") },
                                { keys: ",", action: qsTr("Settings") },
                                { keys: "N / D", action: qsTr("New card or new deck") },
                                { keys: "I / E", action: qsTr("Import a file, or edit the deck file") },
                                { keys: "Ctrl+Z", action: qsTr("Undo a card or deck edit; Ctrl+Shift+Z redo") },
                                { keys: "Esc", action: qsTr("Close, or go back home") },
                                { keys: "Q", action: qsTr("Quit") }
                            ]

                            RowLayout {
                                objectName: modelData.objectName || ""
                                Layout.fillWidth: true
                                spacing: 20

                                Label {
                                    text: modelData.keys
                                    color: theme.accent
                                    font.pixelSize: 13
                                    font.family: "monospace"
                                    Layout.preferredWidth: 100
                                }

                                Label {
                                    objectName: modelData.objectName ? modelData.objectName + "Text" : ""
                                    text: modelData.action
                                    color: win.soft
                                    font.pixelSize: 13
                                    Layout.fillWidth: true
                                    wrapMode: Text.Wrap
                                }
                            }
                        }

                        Label {
                            objectName: "helpUndoNote"
                            Layout.topMargin: 4
                            Layout.fillWidth: true
                            wrapMode: Text.Wrap
                            text: qsTr("Review answers are not undoable, so a lapse cannot be erased by accident. Card and deck edits are.")
                            color: win.muted
                            font.pixelSize: 12
                        }
                    }
                }
            }
        }
    }

    Rectangle {
        anchors.fill: parent
        visible: win.statsVisible
        color: win.withAlpha(theme.background, 0.88)

        MouseArea {
            anchors.fill: parent
            onClicked: win.statsVisible = false
        }

        Rectangle {
            objectName: "statsPanel"
            anchors.centerIn: parent
            width: Math.min(parent.width - 80, 720)
            height: Math.min(parent.height - 40, Math.max(320, statsColumn.implicitHeight + 96))
            radius: win.clampedRadius(12)
            color: win.panel
            border.width: 1
            border.color: win.withAlpha(theme.accent, 0.5)

            ScrollView {
                id: statsScroll
                objectName: "statsScroll"
                anchors.fill: parent
                anchors.margins: 28
                anchors.bottomMargin: 60
                clip: true
                contentWidth: width
                contentHeight: statsColumn.implicitHeight
                ScrollBar.vertical: ScrollBar {
                    policy: ScrollBar.AlwaysOn
                    visible: size < 0.999
                }

                ColumnLayout {
                    id: statsColumn
                    objectName: "statsColumn"
                    width: statsScroll.width
                    spacing: 10

                    Label {
                        text: qsTr("Stats")
                        color: win.text
                        font.pixelSize: 19
                        font.weight: Font.DemiBold
                    }

                    Repeater {
                        model: [
                            [qsTr("Reviews today"), (statsData.studyDayRatings || 0)],
                            [qsTr("Accuracy today"), (statsData.accuracy || 0) + "%"],
                            [qsTr("New cards today"), qsTr("%1 of %2").arg(statsData.newCardsOnStudyDay || 0).arg(statsData.newCardAllowance || 0)],
                            [qsTr("Due now"), (statsData.due || 0)],
                            [qsTr("Streak"), qsTr("%1 days").arg(statsData.streak || 0)],
                            [qsTr("Total reviews"), (statsData.totalRatings || 0)],
                            [qsTr("Cards"), (statsData.cards || 0)],
                            [qsTr("Decks"), (statsData.decks || 0)],
                            [qsTr("This session"), qsTr("%1 reviews · %2 Good").arg(statsData.sessionReviewed || 0).arg(statsData.sessionGood || 0)]
                        ]

                        RowLayout {
                            objectName: "statsRow"
                            Layout.fillWidth: true
                            Label {
                                Layout.fillWidth: true
                                objectName: "statsRowLabel"
                                text: modelData[0]
                                color: win.muted
                                font.pixelSize: 13
                            }
                            Label {
                                objectName: "statsRowValue"
                                text: modelData[1]
                                color: theme.accent
                                font.pixelSize: 13
                                font.weight: Font.DemiBold
                            }
                        }
                    }

                    ScheduleHeatmap {
                        Layout.fillWidth: true
                        Layout.topMargin: 6
                        days: win.forecastDays
                    }

                    CardCompositionChart {
                        Layout.fillWidth: true
                        slices: win.forecastSlices
                    }

                }
            }

            RowLayout {
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                anchors.leftMargin: 28
                anchors.rightMargin: 28
                anchors.bottomMargin: 18

                Label {
                    objectName: "statsCloseHint"
                    text: qsTr("Press S or Esc to close")
                    color: win.muted
                    font.pixelSize: 11
                }

                Label {
                    objectName: "statsScrollHint"
                    visible: statsScroll.contentHeight > statsScroll.height + 1
                    text: qsTr("Scroll for more")
                    color: win.muted
                    font.pixelSize: 11
                }

                Item { Layout.fillWidth: true }

                LinkButton {
                    objectName: "statsCloseButton"
                    text: qsTr("Close (Esc)")
                    onClicked: win.statsVisible = false
                }
            }
        }
    }

    // ------------------------------------------------------------ dialogs
    Dialog {
        id: newDeckDialog
        objectName: "newDeckDialog"
        property string errorText: ""
        modal: true
        anchors.centerIn: parent
        width: Math.min(420, win.width - 40)
        padding: 24
        closePolicy: Popup.CloseOnEscape
        background: Rectangle {
            color: win.panel
            radius: win.clampedRadius(12)
            border.width: 1
            border.color: win.border
        }
        function submit() {
            const name = deckNameField.text.trim()
            if (name.length === 0) {
                errorText = qsTr("Enter a deck name.")
                return
            }
            errorText = ""
            if (!backend.newDeck(name))
                return
            deckNameField.text = ""
            close()
        }
        onOpened: {
            errorText = ""
            deckNameField.forceActiveFocus()
        }
        onClosed: keyHandler.forceActiveFocus()
        Connections {
            target: backend
            function onErrorOccurred(message) {
                if (newDeckDialog.opened)
                    newDeckDialog.errorText = message
            }
        }

        ColumnLayout {
            anchors.fill: parent
            spacing: 12

            Label {
                text: qsTr("New deck")
                color: win.text
                font.pixelSize: 20
                font.weight: Font.DemiBold
            }

            InputField {
                id: deckNameField
                objectName: "newDeckNameField"
                Layout.fillWidth: true
                placeholderText: qsTr("Deck name")
                onAccepted: newDeckDialog.submit()
            }

            Label {
                objectName: "newDeckError"
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                visible: newDeckDialog.errorText.length > 0
                text: newDeckDialog.errorText
                color: theme.red
                font.pixelSize: 12
            }

            RowLayout {
                Layout.fillWidth: true
                Item { Layout.fillWidth: true }
                ActionButton {
                    label: qsTr("Cancel")
                    onClicked: newDeckDialog.close()
                }
                ActionButton {
                    objectName: "newDeckCreateButton"
                    primary: true
                    label: qsTr("Create")
                    onClicked: newDeckDialog.submit()
                }
            }
        }
    }

    Dialog {
        id: newCardDialog
        objectName: "newCardDialog"
        property string errorText: ""
        modal: true
        anchors.centerIn: parent
        width: Math.min(580, win.width - 40)
        padding: 24
        closePolicy: Popup.CloseOnEscape
        background: Rectangle {
            color: win.panel
            radius: win.clampedRadius(12)
            border.width: 1
            border.color: win.border
        }
        function submit() {
            if (backend.currentDeck.length === 0) {
                errorText = qsTr("Create a deck first.")
                return
            }
            errorText = ""
            if (!backend.addCardDetails(newQuestion.text, newAnswer.text,
                                        newType.currentIndex === 1 ? "cloze" : "basic", newTags.text))
                return
            newQuestion.text = ""
            newAnswer.text = ""
            newTags.text = ""
            newType.currentIndex = 0
            close()
        }
        onOpened: {
            errorText = ""
            newQuestion.forceActiveFocus()
        }
        onClosed: keyHandler.forceActiveFocus()
        Connections {
            target: backend
            function onErrorOccurred(message) {
                if (newCardDialog.opened)
                    newCardDialog.errorText = message
            }
        }

        ColumnLayout {
            anchors.fill: parent
            spacing: 10

            Label {
                text: qsTr("New card", "editor dialog title")
                color: win.text
                font.pixelSize: 20
                font.weight: Font.DemiBold
            }

            TextBox {
                id: newQuestion
                objectName: "newCardQuestion"
                Layout.fillWidth: true
                Layout.preferredHeight: 84
                placeholderText: qsTr("Question (LaTeX with \\( ... \\))")
            }

            TextBox {
                id: newAnswer
                objectName: "newCardAnswer"
                Layout.fillWidth: true
                Layout.preferredHeight: 84
                placeholderText: qsTr("Answer (cloze cards: write the sentence in the question)")
            }

            RowLayout {
                Layout.fillWidth: true
                SelectField {
                    id: newType
                    objectName: "newCardTypeSelect"
                    implicitWidth: 130
                    model: [qsTr("Basic"), qsTr("Cloze")]
                }
                InputField {
                    id: newTags
                    Layout.fillWidth: true
                    placeholderText: qsTr("Tags, comma separated")
                }
            }

            RowLayout {
                Layout.fillWidth: true
                visible: backend.currentDeck.length === 0
                Label {
                    Layout.fillWidth: true
                    text: qsTr("No deck selected.")
                    color: theme.yellow
                    font.pixelSize: 11
                }
                ActionButton {
                    objectName: "newCardCreateDeckButton"
                    compact: true
                    label: qsTr("Create deck")
                    onClicked: {
                        newCardDialog.close()
                        newDeckDialog.open()
                    }
                }
            }

            Label {
                objectName: "newCardError"
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                visible: newCardDialog.errorText.length > 0
                text: newCardDialog.errorText
                color: theme.red
                font.pixelSize: 12
            }

            RowLayout {
                Layout.fillWidth: true
                Item { Layout.fillWidth: true }
                ActionButton {
                    label: qsTr("Cancel")
                    onClicked: newCardDialog.close()
                }
                ActionButton {
                    objectName: "newCardAddButton"
                    primary: true
                    label: qsTr("Add card")
                    onClicked: newCardDialog.submit()
                }
            }
        }
    }

    Dialog {
        id: editCardDialog
        objectName: "editCardDialog"
        property string errorText: ""
        modal: true
        anchors.centerIn: parent
        width: Math.min(580, win.width - 40)
        padding: 24
        closePolicy: Popup.CloseOnEscape
        background: Rectangle {
            color: win.panel
            radius: win.clampedRadius(12)
            border.width: 1
            border.color: win.border
        }
        function submit() {
            errorText = ""
            if (!backend.updateCard(win.editCardId, editQuestion.text, editAnswer.text,
                                    editType.currentIndex === 1 ? "cloze" : "basic", editTags.text))
                return
            close()
        }
        onOpened: {
            errorText = ""
            editQuestion.forceActiveFocus()
        }
        onClosed: keyHandler.forceActiveFocus()
        Connections {
            target: backend
            function onErrorOccurred(message) {
                if (editCardDialog.opened)
                    editCardDialog.errorText = message
            }
        }

        ColumnLayout {
            anchors.fill: parent
            spacing: 10

            Label {
                text: qsTr("Edit card")
                color: win.text
                font.pixelSize: 20
                font.weight: Font.DemiBold
            }

            TextBox {
                id: editQuestion
                objectName: "editCardQuestion"
                Layout.fillWidth: true
                Layout.preferredHeight: 84
            }

            TextBox {
                id: editAnswer
                objectName: "editCardAnswer"
                Layout.fillWidth: true
                Layout.preferredHeight: 84
            }

            RowLayout {
                Layout.fillWidth: true
                SelectField {
                    id: editType
                    objectName: "editCardTypeSelect"
                    implicitWidth: 130
                    model: [qsTr("Basic"), qsTr("Cloze")]
                }
                InputField {
                    id: editTags
                    Layout.fillWidth: true
                    placeholderText: qsTr("Tags, comma separated")
                }
            }

            Label {
                objectName: "editCardError"
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                visible: editCardDialog.errorText.length > 0
                text: editCardDialog.errorText
                color: theme.red
                font.pixelSize: 12
            }

            RowLayout {
                Layout.fillWidth: true
                Item { Layout.fillWidth: true }
                ActionButton {
                    label: qsTr("Cancel")
                    onClicked: editCardDialog.close()
                }
                ActionButton {
                    objectName: "editCardSaveButton"
                    primary: true
                    label: qsTr("Save")
                    onClicked: editCardDialog.submit()
                }
            }
        }
    }

    Dialog {
        id: studyCardDialog
        objectName: "studyCardDialog"
        modal: true
        anchors.centerIn: parent
        width: Math.min(440, win.width - 40)
        padding: 24
        closePolicy: Popup.CloseOnEscape
        background: Rectangle {
            color: win.panel
            radius: win.clampedRadius(12)
            border.width: 1
            border.color: win.border
        }
        onClosed: keyHandler.forceActiveFocus()

        ColumnLayout {
            anchors.fill: parent
            spacing: 10

            Label {
                text: qsTr("Card actions")
                color: win.text
                font.pixelSize: 20
                font.weight: Font.DemiBold
            }

            Label {
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                text: qsTr("Pause skips this card until the next study day. Suspend keeps it out of Review and Cram until you restore it. Delete removes it from the deck file; Ctrl+Z can undo.")
                color: win.soft
                font.pixelSize: 13
            }

            ActionButton {
                id: studyPauseButton
                objectName: "studyPauseCardButton"
                Layout.fillWidth: true
                label: qsTr("Pause until tomorrow")
                onClicked: {
                    backend.pauseCurrentCard()
                    studyCardDialog.close()
                }
            }

            ActionButton {
                objectName: "studySuspendCardButton"
                Layout.fillWidth: true
                label: qsTr("Suspend card")
                onClicked: {
                    backend.suspendCurrentCard()
                    studyCardDialog.close()
                }
            }

            ActionButton {
                objectName: "studyDeleteCardButton"
                Layout.fillWidth: true
                danger: true
                label: qsTr("Delete card")
                onClicked: {
                    backend.removeCurrentCard()
                    studyCardDialog.close()
                }
            }

            ActionButton {
                objectName: "studyUnsuspendAllButton"
                Layout.fillWidth: true
                visible: backend.deckSuspended > 0
                label: qsTr("Unsuspend all in this deck (%1)").arg(backend.deckSuspended)
                onClicked: {
                    backend.unsuspendAllCards()
                    studyCardDialog.close()
                }
            }

            RowLayout {
                Layout.fillWidth: true
                Item { Layout.fillWidth: true }
                ActionButton {
                    label: qsTr("Cancel")
                    onClicked: studyCardDialog.close()
                }
            }
        }

        onOpened: studyPauseButton.forceActiveFocus()
    }

    Dialog {
        id: deleteDeckDialog
        modal: true
        anchors.centerIn: parent
        width: Math.min(440, win.width - 40)
        padding: 24
        closePolicy: Popup.CloseOnEscape
        background: Rectangle {
            color: win.panel
            radius: win.clampedRadius(12)
            border.width: 1
            border.color: win.withAlpha(theme.red, 0.5)
        }
        onClosed: keyHandler.forceActiveFocus()

        ColumnLayout {
            anchors.fill: parent
            spacing: 12

            Label {
                text: qsTr("Delete deck?")
                color: win.text
                font.pixelSize: 20
                font.weight: Font.DemiBold
            }

            Label {
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                text: qsTr("Remove “%1” and all of its cards? Ctrl+Z can undo this.")
                      .arg(win.pendingDeck)
                color: win.soft
                font.pixelSize: 13
            }

            RowLayout {
                Layout.fillWidth: true
                Item { Layout.fillWidth: true }
                ActionButton {
                    label: qsTr("Cancel")
                    onClicked: deleteDeckDialog.close()
                }
                ActionButton {
                    danger: true
                    label: qsTr("Delete")
                    onClicked: {
                        backend.deleteDeck(win.pendingDeck)
                        deleteDeckDialog.close()
                    }
                }
            }
        }
    }

    // Read-only Flashcard preview from the Library: the same text Study shows,
    // including a Cloze card's hidden blanks, without starting a session.
    Dialog {
        id: cardPreviewDialog
        objectName: "cardPreviewDialog"
        property string previewQuestion: ""
        property string previewAnswer: ""
        property string previewMeta: ""
        modal: true
        anchors.centerIn: parent
        width: Math.min(560, win.width - 40)
        padding: 24
        closePolicy: Popup.CloseOnEscape
        background: Rectangle {
            color: win.panel
            radius: win.clampedRadius(12)
            border.width: 1
            border.color: win.withAlpha(theme.accent, 0.4)
        }
        onClosed: keyHandler.forceActiveFocus()

        ColumnLayout {
            anchors.fill: parent
            spacing: 14

            RowLayout {
                Layout.fillWidth: true

                Label {
                    text: qsTr("Card preview")
                    color: win.text
                    font.pixelSize: 19
                    font.weight: Font.DemiBold
                }

                Item { Layout.fillWidth: true }

                LinkButton {
                    objectName: "cardPreviewClose"
                    text: qsTr("Close (Esc)")
                    onClicked: cardPreviewDialog.close()
                }
            }

            Label {
                objectName: "cardPreviewQuestion"
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                text: cardPreviewDialog.previewQuestion
                color: win.text
                font.pixelSize: 22
                font.weight: Font.DemiBold
            }

            Rectangle {
                Layout.fillWidth: true
                height: 1
                color: win.border
            }

            Label {
                objectName: "cardPreviewAnswer"
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                text: cardPreviewDialog.previewAnswer
                color: theme.accent
                font.pixelSize: 17
            }

            Label {
                objectName: "cardPreviewMeta"
                Layout.fillWidth: true
                visible: text.length > 0
                text: cardPreviewDialog.previewMeta
                color: win.muted
                font.pixelSize: 11
            }

            RowLayout {
                Layout.fillWidth: true
                Item { Layout.fillWidth: true }
                ActionButton {
                    label: qsTr("Close")
                    hint: "Esc"
                    onClicked: cardPreviewDialog.close()
                }
            }
        }
    }

    // The Test summary's second action: copy the missed Cards into a new Deck.
    Dialog {
        id: testDeckDialog
        objectName: "testDeckDialog"
        property string errorText: ""
        modal: true
        anchors.centerIn: parent
        width: Math.min(460, win.width - 40)
        padding: 24
        closePolicy: Popup.CloseOnEscape
        background: Rectangle {
            color: win.panel
            radius: win.clampedRadius(12)
            border.width: 1
            border.color: win.border
        }
        function submit() {
            const name = testDeckName.text.trim()
            if (name.length === 0) {
                errorText = qsTr("Enter a deck name.")
                return
            }
            errorText = ""
            if (!backend.createDeckFromTestMissed(name))
                return
            close()
            win.goHome()
        }
        onOpened: {
            errorText = ""
            testDeckName.text = qsTr("%1 missed").arg(backend.currentDeck)
            testDeckName.forceActiveFocus()
            testDeckName.selectAll()
        }
        onClosed: keyHandler.forceActiveFocus()
        Connections {
            target: backend
            function onErrorOccurred(message) {
                if (testDeckDialog.opened)
                    testDeckDialog.errorText = message
            }
        }

        ColumnLayout {
            anchors.fill: parent
            spacing: 12

            Label {
                text: qsTr("New deck from misses")
                color: win.text
                font.pixelSize: 20
                font.weight: Font.DemiBold
            }

            Label {
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                text: qsTr("Copies the %1 missed cards into a new deck. The original deck is unchanged.")
                      .arg(backend.testMissed.length)
                color: win.soft
                font.pixelSize: 13
            }

            InputField {
                id: testDeckName
                objectName: "testDeckNameField"
                Layout.fillWidth: true
                placeholderText: qsTr("Deck name")
                onAccepted: testDeckDialog.submit()
            }

            Label {
                objectName: "testDeckError"
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                visible: testDeckDialog.errorText.length > 0
                text: testDeckDialog.errorText
                color: theme.red
                font.pixelSize: 12
            }

            RowLayout {
                Layout.fillWidth: true
                Item { Layout.fillWidth: true }
                ActionButton {
                    label: qsTr("Cancel")
                    onClicked: testDeckDialog.close()
                }
                ActionButton {
                    objectName: "testDeckCreateButton"
                    primary: true
                    label: qsTr("Create deck")
                    onClicked: testDeckDialog.submit()
                }
            }
        }
    }

    FileDialog {
        id: importFilePicker
        objectName: "importFilePicker"
        title: qsTr("Choose a file to import")
        fileMode: FileDialog.OpenFile
        nameFilters: [qsTr("Importable files (*.apkg *.csv *.tsv *.txt)"), qsTr("Anki packages (*.apkg)"),
            qsTr("CSV, TSV and text (*.csv *.tsv *.txt)")]
        onAccepted: importDialog.choosePath(selectedFile)
    }

    Dialog {
        id: importDialog
        objectName: "importDialog"
        // The file picker uses the platform dialog, which reaches the desktop
        // portal on portal-backed systems.
        property string errorText: ""
        property string summary: ""
        property string summaryProblems: ""
        modal: true
        anchors.centerIn: parent
        width: Math.min(560, win.width - 40)
        padding: 24
        closePolicy: Popup.CloseOnEscape
        background: Rectangle {
            color: win.panel
            radius: win.clampedRadius(12)
            border.width: 1
            border.color: win.border
        }
        function choosePath(url) {
            const text = url.toString()
            importPathField.text = text.startsWith("file://") ? decodeURIComponent(text.substring(7)) : text
        }
        function targetDeck() {
            const index = importDeckCombo.currentIndex
            return index >= 0 && index < backend.deckList.length
                   ? backend.deckList[index].name : backend.currentDeck
        }
        function submit() {
            const path = importPathField.text.trim()
            if (path.length === 0) {
                errorText = qsTr("Choose a file to import.")
                return
            }
            errorText = ""
            summary = ""
            summaryProblems = ""
            if (!backend.importFrom(path, targetDeck()))
                return
            const info = backend.lastImport
            summary = qsTr("Imported %1 · skipped %2 · failed %3")
                      .arg(info.imported).arg(info.skipped).arg(info.failed)
            const problems = info.problems || []
            summaryProblems = problems.join("\n")
            importPathField.text = ""
        }
        onOpened: {
            errorText = ""
            summary = ""
            summaryProblems = ""
            importDeckCombo.currentIndex = Math.max(0, win.deckIndex(backend.currentDeck))
            importPathField.forceActiveFocus()
        }
        onClosed: keyHandler.forceActiveFocus()
        Connections {
            target: backend
            function onErrorOccurred(message) {
                if (importDialog.opened)
                    importDialog.errorText = message
            }
        }

        ColumnLayout {
            anchors.fill: parent
            spacing: 12

            Label {
                text: qsTr("Import cards")
                color: win.text
                font.pixelSize: 20
                font.weight: Font.DemiBold
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: 10

                Label {
                    text: qsTr("Import into")
                    color: win.muted
                    font.pixelSize: 12
                    Layout.alignment: Qt.AlignVCenter
                }

                SelectField {
                    id: importDeckCombo
                    objectName: "importDeckCombo"
                    Layout.fillWidth: true
                    model: backend.deckList
                    textRole: "name"
                    currentIndex: Math.max(0, win.deckIndex(backend.currentDeck))
                }
            }

            // The format note sits in the same bordered panel as the rest of the
            // dialog rather than as loose text between two fields.
            Panel {
                Layout.fillWidth: true
                implicitHeight: importFormatHelp.implicitHeight + 20

                Label {
                    id: importFormatHelp
                    objectName: "importFormatHelp"
                    anchors.fill: parent
                    anchors.margins: 10
                    wrapMode: Text.Wrap
                    text: qsTr("Import .apkg, .csv, .tsv or .txt. CSV/TSV rows are question, answer, then optional comma-separated tags, in UTF-8; rows without a question or answer are skipped. .apkg needs the unzip command, and zstd for modern packages.")
                    color: win.muted
                    font.pixelSize: 11
                }
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: 10

                InputField {
                    id: importPathField
                    objectName: "importPathField"
                    Layout.fillWidth: true
                    placeholderText: qsTr("Path to .apkg, .csv or .tsv")
                    onAccepted: importDialog.submit()
                }

                ActionButton {
                    objectName: "importBrowseButton"
                    compact: true
                    label: qsTr("Browse…")
                    onClicked: importFilePicker.open()
                }
            }

            Label {
                objectName: "importError"
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                visible: importDialog.errorText.length > 0
                text: importDialog.errorText
                color: theme.red
                font.pixelSize: 12
            }

            Label {
                objectName: "importSummary"
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                visible: importDialog.summary.length > 0
                text: importDialog.summary
                color: theme.green
                font.pixelSize: 13
                font.weight: Font.DemiBold
            }

            Label {
                objectName: "importSummaryProblems"
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                visible: importDialog.summaryProblems.length > 0
                text: importDialog.summaryProblems
                color: win.muted
                font.pixelSize: 11
            }

            RowLayout {
                Layout.fillWidth: true
                Item { Layout.fillWidth: true }
                ActionButton {
                    label: importDialog.summary.length > 0 ? qsTr("Close") : qsTr("Cancel")
                    onClicked: importDialog.close()
                }
                ActionButton {
                    objectName: "importSubmitButton"
                    primary: true
                    label: qsTr("Import")
                    onClicked: importDialog.submit()
                }
            }
        }
    }

    Dialog {
        id: deckSwitchDialog
        objectName: "deckSwitchDialog"
        modal: true
        anchors.centerIn: parent
        width: Math.min(460, win.width - 40)
        padding: 24
        closePolicy: Popup.CloseOnEscape
        background: Rectangle {
            color: win.panel
            radius: win.clampedRadius(12)
            border.width: 1
            border.color: win.withAlpha(theme.accent, 0.5)
        }
        onClosed: {
            win.pendingLibraryDeck = ""
            keyHandler.forceActiveFocus()
        }

        ColumnLayout {
            anchors.fill: parent
            spacing: 12

            Label {
                text: qsTr("Switch deck?")
                color: win.text
                font.pixelSize: 20
                font.weight: Font.DemiBold
            }

            Label {
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                text: qsTr("Switching to “%1” ends the current Study session. Ratings already made are saved, and the new session starts fresh.")
                      .arg(win.pendingLibraryDeck)
                color: win.soft
                font.pixelSize: 13
            }

            RowLayout {
                Layout.fillWidth: true
                Item { Layout.fillWidth: true }
                ActionButton {
                    label: qsTr("Cancel")
                    onClicked: deckSwitchDialog.close()
                }
                ActionButton {
                    objectName: "deckSwitchConfirm"
                    primary: true
                    label: qsTr("Switch deck")
                    onClicked: win.confirmDeckSwitch()
                }
            }
        }
    }

    Popup {
        id: noticePopup
        objectName: "noticePopup"
        parent: win.contentItem
        x: (win.width - width) / 2
        y: win.height - implicitHeight - 24
        width: Math.min(520, win.width - 48)
        visible: noticeTimer.running
        padding: 12
        background: Rectangle {
            color: win.panel
            radius: win.clampedRadius(8)
            border.width: 1
            border.color: win.withAlpha(theme.red, 0.6)
        }
        contentItem: RowLayout {
            spacing: 12

            Label {
                objectName: "noticeLabel"
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                text: noticeMessage
                color: win.text
                font.pixelSize: 13
            }

            LinkButton {
                objectName: "noticeDismiss"
                text: qsTr("Dismiss")
                onClicked: noticeTimer.stop()
            }
        }
    }

    Timer {
        id: noticeTimer
        interval: 6000
    }

    Connections {
        target: backend
        function onErrorOccurred(message) {
            noticeMessage = message
            noticeTimer.restart()
        }
    }

    Component.onCompleted: keyHandler.forceActiveFocus()
}
