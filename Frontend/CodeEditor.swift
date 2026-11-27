import AppKit
import CoreText
import QuartzCore

@MainActor
protocol CodeEditorHost: AnyObject {
    func codeEditorTextDidChange(_ editor: CodeEditor)
    /// Focus, selection, find, or display state changed.
    func codeEditorStateDidChange(_ editor: CodeEditor)
    func codeEditorTextScaleDidChange(_ editor: CodeEditor)
    /// The point is in `editor.layer` coordinates.
    func codeEditor(_ editor: CodeEditor, didActivateAccessory identifier: String, at point: CGPoint)
    func codeEditor(_ editor: CodeEditor, resolvedColor color: NSColor) -> CGColor
}

/// A CALayer-based plain-text code editor: unwrapped monospaced lines, two-axis scrolling,
/// pinch and button zoom, selection, a find bar, and accessibility text queries.
/// The host forwards events in `layer` coordinates and routes text input by field ID.
@MainActor
final class CodeEditor: SingleLineTextInputControllerDelegate {
    struct Accessory {
        let identifier: String
        let symbolName: String
        let title: String
    }

    struct AccessibilityControl {
        let frame: CGRect
        let label: String
    }

    static let minimumTextScale: CGFloat = 0.25
    static let maximumTextScale: CGFloat = 3

    let layer = CALayer()
    let fieldID: UUID
    var findFieldID: UUID { findBar.inputController.identifier }
    weak var host: (any CodeEditorHost)?
    var placeholder = "" { didSet { if placeholder != oldValue { updateDecorations() } } }
    var tabText = "\t"
    var accessories: [Accessory] = []
    var highlightedRange: Range<Int>?
    var isActive = true {
        didSet { if isActive != oldValue { updateDisplay() } }
    }

    private(set) var textScale: CGFloat = 1
    private(set) var scrollX: CGFloat = 0
    private(set) var scrollY: CGFloat = 0

    private lazy var inputController: SingleLineTextInputController<CodeEditor> = {
        let controller = SingleLineTextInputController<CodeEditor>(
            identifier: fieldID,
            acceptedPasteboardTypeIdentifiers: Self.pasteboardTypes)
        controller.allowsNewlines = true
        controller.delegate = self
        return controller
    }()
    private lazy var findBar: TextFindBar<CodeEditor> = {
        let bar = TextFindBar<CodeEditor>(identifier: UUID(), delegate: self)
        bar.host = self
        return bar
    }()
    private let elasticScrolling: ElasticScrollController
    private let scrollSurfaceKey: String

    private let toolbarLayer = CALayer()
    private let toolbarDivider = CALayer()
    private let clipLayer = CALayer()
    private let surface = CodeTextSurfaceLayer()
    private let decorationLayer = CALayer()
    private let caretLayer = CALayer()

    private var textLayout = CodeTextLayout(text: "")
    private var retainedSelection: Range<Int>?
    private var lastText = ""
    private var lastCursor = 0
    private var isSynchronizing = false
    private var isDraggingSelection = false
    private var pendingTextScale: CGFloat?
    private var pendingTextScaleAnchor = CGPoint.zero
    private var textScaleUpdateScheduled = false

    private var findButtonFrame = CGRect.zero
    private var zoomOutFrame = CGRect.zero
    private var zoomResetFrame = CGRect.zero
    private var zoomInFrame = CGRect.zero
    private var accessoryFrames: [(frame: CGRect, identifier: String, title: String)] = []

    private let toolbarHeight: CGFloat = 36
    private let paddingX: CGFloat = 12
    private let paddingTop: CGFloat = 10
    private let paddingBottom: CGFloat = 10
    private static let pasteboardTypes = [NSPasteboard.PasteboardType.string.rawValue,
                                          NSPasteboard.PasteboardType.rtf.rawValue]

    init(fieldID: UUID = UUID(), elasticScrolling: ElasticScrollController) {
        self.fieldID = fieldID
        self.elasticScrolling = elasticScrolling
        scrollSurfaceKey = "code-editor-\(fieldID.uuidString)"
        layer.cornerRadius = 7
        layer.masksToBounds = true
        layer.addSublayer(clipLayer)
        layer.addSublayer(toolbarLayer)
        toolbarLayer.addSublayer(toolbarDivider)
        clipLayer.masksToBounds = true
        clipLayer.addSublayer(decorationLayer)
        clipLayer.addSublayer(surface)
        clipLayer.addSublayer(caretLayer)
        caretLayer.isHidden = true
        for item in [layer, toolbarLayer, toolbarDivider, clipLayer, decorationLayer, caretLayer] {
            item.actions = ["position": NSNull(), "bounds": NSNull(), "frame": NSNull(), "hidden": NSNull(),
                            "sublayers": NSNull(), "contents": NSNull(), "backgroundColor": NSNull(), "opacity": NSNull()]
        }
    }

    // MARK: - Text

    var text: String { inputController.text }
    var isEditorFocused: Bool { inputController.isFocused }
    var isFindFocused: Bool { findBar.inputController.isFocused }
    var isFocused: Bool { isEditorFocused || isFindFocused }
    var isFindVisible: Bool { findBar.isVisible }

    var focusedFieldID: UUID? {
        isEditorFocused ? fieldID : isFindFocused ? findFieldID : nil
    }

    func owns(fieldID: UUID) -> Bool {
        fieldID == self.fieldID || fieldID == findFieldID
    }

    /// The selection, retained while the editor is not focused.
    var selection: Range<Int> {
        if isEditorFocused {
            let cursor = inputController.cursorPosition
            return inputController.selectionRange ?? cursor..<cursor
        }
        if let retainedSelection { return retainedSelection }
        let cursor = min(inputController.cursorPosition, text.count)
        return cursor..<cursor
    }

    func setText(_ newText: String, historyKey: String? = nil) {
        let cleaned = Self.cleanText(newText)
        isSynchronizing = true
        if let historyKey {
            inputController.setText(cleaned, historyKey: historyKey)
        } else if cleaned != inputController.text {
            inputController.setText(cleaned)
        }
        isSynchronizing = false
        lastText = cleaned
        if let retainedSelection, retainedSelection.upperBound > cleaned.count {
            self.retainedSelection = nil
        }
        findBar.searchTextDidChange()
        clampScroll()
        updateDisplay()
    }

    /// Replaces the whole text as one undoable edit.
    func replaceAllText(with newText: String) {
        let wasFocused = isEditorFocused
        if !wasFocused {
            isSynchronizing = true
            inputController.focus()
            isSynchronizing = false
        }
        inputController.breakUndoCoalescing()
        inputController.replaceText(range: 0..<inputController.text.count, with: Self.cleanText(newText))
        inputController.breakUndoCoalescing()
        if !wasFocused {
            retainedSelection = nil
            isSynchronizing = true
            inputController.blur()
            isSynchronizing = false
            handleStateChange()
        }
    }

    func resetUndoHistory() {
        inputController.resetUndoHistory()
    }

    func breakUndoCoalescing() {
        inputController.breakUndoCoalescing()
        findBar.inputController.breakUndoCoalescing()
    }

    func resetScroll() {
        scrollX = 0
        scrollY = 0
        updateViewport()
    }

    // MARK: - Focus

    func focus(selectAll: Bool = false) {
        if isFindFocused {
            findBar.inputController.blur()
        }
        let restored = retainedSelection
        retainedSelection = nil
        if !isEditorFocused {
            isSynchronizing = true
            inputController.focus(selectAll: selectAll)
            if !selectAll, let restored {
                inputController.setCursorPosition(restored.lowerBound, modifySelection: false, notifyDelegate: false)
                inputController.setCursorPosition(restored.upperBound, modifySelection: !restored.isEmpty, notifyDelegate: false)
            }
            isSynchronizing = false
        } else if selectAll {
            inputController.selectAll()
        }
        lastCursor = inputController.cursorPosition
        handleStateChange()
    }

    func blur() {
        guard isFocused else { return }
        if isEditorFocused {
            retainedSelection = selection
            isSynchronizing = true
            inputController.blur()
            isSynchronizing = false
        }
        if isFindFocused {
            findBar.inputController.blur()
        }
        handleStateChange()
    }

    func focus(fieldID: UUID) {
        if fieldID == findFieldID {
            focusFindField()
        } else if fieldID == self.fieldID {
            focus()
        }
    }

    func blur(fieldID: UUID) {
        if fieldID == findFieldID, isFindFocused {
            findBar.inputController.blur()
            handleStateChange()
        } else if fieldID == self.fieldID, isEditorFocused {
            blur()
        }
    }

    func setSelection(_ range: Range<Int>) {
        let count = text.count
        let lower = min(max(range.lowerBound, 0), count)
        let upper = min(max(range.upperBound, lower), count)
        if isEditorFocused {
            inputController.setCursorPosition(lower, modifySelection: false, notifyDelegate: false)
            inputController.setCursorPosition(upper, modifySelection: upper > lower)
        } else {
            retainedSelection = lower..<upper
            handleStateChange()
        }
    }

    // MARK: - Find

    func showFind(seedingFromSelection: Bool) {
        if isEditorFocused {
            retainedSelection = selection
            isSynchronizing = true
            inputController.blur()
            isSynchronizing = false
        }
        findBar.open(seedingFromSelection: seedingFromSelection)
    }

    func closeFind() {
        guard findBar.isVisible else { return }
        let refocus = isFindFocused
        findBar.close()
        if refocus {
            focus()
        }
    }

    func resetFind() {
        findBar.reset()
        updateDisplay()
    }

    private func focusFindField() {
        guard findBar.isVisible, !isFindFocused else { return }
        if isEditorFocused {
            retainedSelection = selection
            isSynchronizing = true
            inputController.blur()
            isSynchronizing = false
        }
        findBar.inputController.focus()
    }

    // MARK: - Text input routing

    func insertText(_ value: String, replacementRange: Range<Int>?) {
        if isFindFocused {
            let controller = findBar.inputController
            let cleaned = Self.cleanSingleLine(value)
            if let replacementRange {
                controller.replaceText(range: clamped(replacementRange, count: controller.text.count), with: cleaned)
            } else {
                controller.insertText(cleaned)
            }
            return
        }
        if !isEditorFocused { focus() }
        let cleaned = Self.cleanText(value)
        inputController.insertText(cleaned, replacementRange: replacementRange.map { clamped($0, count: text.count) })
    }

    func setMarkedText(_ value: String, selectedLocation: Int, selectedLength: Int, replacementRange: Range<Int>?) {
        let controller = isFindFocused ? findBar.inputController : inputController
        if !isFocused { focus() }
        let cleaned = isFindFocused ? Self.cleanSingleLine(value) : Self.cleanText(value)
        controller.setMarkedText(cleaned,
                                 selectedLocation: min(selectedLocation, cleaned.count),
                                 selectedLength: selectedLength,
                                 replacementRange: replacementRange.map { clamped($0, count: controller.text.count) })
    }

    func unmarkText() {
        if isFindFocused {
            findBar.inputController.unmarkText()
        } else {
            inputController.unmarkText()
        }
    }

    /// Returns false for commands the host should handle, such as `cancelOperation` with find closed.
    func performTextCommand(_ command: String) -> Bool {
        switch command {
        case "find", "showFindPanel":
            showFind(seedingFromSelection: !isFindFocused)
            return true
        case "findNext":
            findBar.findNext()
            return true
        case "findPrevious":
            findBar.findNext(backward: true)
            return true
        case "useSelectionForFind":
            findBar.useSelectionForFind()
            return true
        case "cancelOperation":
            guard findBar.isVisible else { return false }
            closeFind()
            return true
        default:
            break
        }
        if isFindFocused {
            switch command {
            case "insertTab", "insertBacktab":
                focus()
            case "saveDocument":
                return false
            default:
                findBar.performCommand(command)
            }
            return true
        }
        guard isEditorFocused else { return false }
        switch command {
        case "insertTab":
            inputController.insertText(tabText)
        case "insertBacktab", "saveDocument":
            return false
        case "pageUp", "scrollPageUp":
            scrollBy(y: -max(clipHeight - 32, 16))
        case "pageDown", "scrollPageDown":
            scrollBy(y: max(clipHeight - 32, 16))
        default:
            inputController.performCommand(command)
        }
        return true
    }

    /// Handles find shortcuts that arrive as raw key events.
    func keyDown(keyCode: UInt16, charactersIgnoringModifiers: String?, modifierFlags: NSEvent.ModifierFlags) -> Bool {
        findBar.submitsBackward = modifierFlags.contains(.shift)
        let commandOnly = modifierFlags.contains(.command) &&
            !modifierFlags.contains(.option) && !modifierFlags.contains(.control)
        if commandOnly {
            switch charactersIgnoringModifiers?.lowercased() {
            case "f":
                showFind(seedingFromSelection: !isFindFocused)
                return true
            case "g":
                findBar.findNext(backward: modifierFlags.contains(.shift))
                return true
            case "e":
                findBar.useSelectionForFind()
                return true
            default:
                return false
            }
        }
        if keyCode == 53, findBar.isVisible, !isFocused {
            closeFind()
            return true
        }
        return false
    }

    func setCursorPosition(fieldID: UUID, position: Int, modifySelection: Bool) {
        if fieldID == findFieldID {
            focusFindField()
            findBar.inputController.setCursorPosition(position, modifySelection: modifySelection)
        } else {
            if !isEditorFocused { focus() }
            inputController.setCursorPosition(position, modifySelection: modifySelection)
        }
    }

    func enabledEditCommands(in requested: OuterframeEditCommandSet) -> OuterframeEditCommandSet {
        var commands: OuterframeEditCommandSet = [.find]
        if !findBar.query.isEmpty { commands.formUnion([.findNext, .findPrevious]) }
        if isFindFocused {
            commands.formUnion(findBar.inputController.enabledEditCommands(in: requested))
        } else if isEditorFocused {
            commands.formUnion(inputController.enabledEditCommands(in: requested))
        }
        return commands.intersection(requested)
    }

    var acceptedPasteboardTypes: [String] {
        isFocused ? Self.pasteboardTypes : []
    }

    func copySelection() -> String? {
        let controller = isFindFocused ? findBar.inputController : inputController
        guard controller.isFocused, let selected = controller.selectedTextContent(), !selected.isEmpty else { return nil }
        return selected
    }

    func cutSelection() -> String? {
        let controller = isFindFocused ? findBar.inputController : inputController
        guard controller.isFocused, let selected = controller.cutSelectedTextContent(), !selected.isEmpty else { return nil }
        return selected
    }

    @discardableResult
    func paste(_ items: [OuterframeContentPasteboardItem]) -> Bool {
        guard isFocused else { return false }
        for item in items {
            var value: String?
            if let representation = item.representations.first(where: { $0.typeIdentifier == NSPasteboard.PasteboardType.string.rawValue }) {
                value = String(data: representation.data, encoding: .utf8)
            } else if let representation = item.representations.first(where: { $0.typeIdentifier == NSPasteboard.PasteboardType.rtf.rawValue }) {
                value = (try? NSAttributedString(data: representation.data,
                                                 options: [.documentType: NSAttributedString.DocumentType.rtf],
                                                 documentAttributes: nil))?.string
            }
            guard let value else { continue }
            if isFindFocused {
                findBar.inputController.pasteText(Self.cleanSingleLine(value))
            } else {
                inputController.pasteText(Self.cleanText(value))
            }
            return true
        }
        return false
    }

    func contextMenu(at point: CGPoint) -> (items: [OuterframeContextMenuItem], selectedText: NSAttributedString?)? {
        guard textAreaFrame.contains(point) else { return nil }
        let index = characterIndex(at: point)
        if !isEditorFocused { focus() }
        if !selection.contains(index) || selection.isEmpty {
            inputController.setCursorPosition(index, modifySelection: false)
        }
        let selected = inputController.selectedTextContent() ?? ""
        let items = [
            OuterframeContextMenuItem(id: "cut", title: "Cut", action: .standardCut, isEnabled: !selected.isEmpty),
            OuterframeContextMenuItem(id: "copy", title: "Copy", action: .standardCopy, isEnabled: !selected.isEmpty),
            OuterframeContextMenuItem(id: "paste", title: "Paste", action: .standardPaste, isEnabled: true)
        ]
        let attributed = selected.isEmpty ? nil : NSAttributedString(string: selected, attributes: [.font: CodeTextLayout.font])
        return (items, attributed)
    }

    // MARK: - Mouse and scrolling

    /// Points are in `layer` coordinates.
    func mouseDown(at point: CGPoint, clickCount: Int, modifierFlags: NSEvent.ModifierFlags) {
        isDraggingSelection = false
        if toolbarLayer.frame.contains(point) {
            let toolbarPoint = CGPoint(x: point.x - toolbarLayer.frame.minX, y: point.y - toolbarLayer.frame.minY)
            handleToolbarClick(at: toolbarPoint, clickCount: clickCount, modifierFlags: modifierFlags, layerPoint: point)
            return
        }
        guard textAreaFrame.contains(point) else { return }
        let wasFocused = isEditorFocused
        let index = characterIndex(at: point)
        if !wasFocused { focus() }
        switch clickCount {
        case 3...:
            selectLine(containing: index)
        case 2:
            inputController.selectWord(at: index)
        default:
            inputController.setCursorPosition(index, modifySelection: modifierFlags.contains(.shift) && wasFocused)
            isDraggingSelection = true
        }
    }

    func mouseDragged(to point: CGPoint) {
        guard isDraggingSelection, isEditorFocused else { return }
        inputController.setCursorPosition(characterIndex(at: point), modifySelection: true)
    }

    func mouseUp() {
        isDraggingSelection = false
    }

    var isScrollTracking: Bool {
        elasticScrolling.isActive(scrollSurfaceKey)
    }

    func isTextArea(_ point: CGPoint) -> Bool {
        textAreaFrame.contains(point)
    }

    func scroll(delta: CGPoint, precise: Bool, phase: NSEvent.Phase, momentumPhase: NSEvent.Phase) {
        let multiplier: CGFloat = precise ? 1 : lineHeight * 3
        let clip = clipHeight
        scrollY = elasticScrolling.scroll(scrollSurfaceKey, by: -delta.y * multiplier, offset: scrollY,
                                          maximum: maximumScrollY, viewport: clip,
                                          phase: phase, momentumPhase: momentumPhase,
                                          precise: precise, direction: 1) { [weak self] in
            self.map { [$0.clipLayer] } ?? []
        }
        scrollX = min(max(scrollX - delta.x * multiplier, 0), maximumScrollX)
        updateViewport()
    }

    func scrollBy(y: CGFloat) {
        scrollY = min(max(scrollY + y, 0), maximumScrollY)
        updateViewport()
    }

    func magnify(by amount: CGFloat, at point: CGPoint) {
        guard amount.isFinite else { return }
        let base = pendingTextScale ?? textScale
        pendingTextScale = min(max(base * (1 + amount), Self.minimumTextScale), Self.maximumTextScale)
        pendingTextScaleAnchor = CGPoint(x: point.x - clipLayer.frame.minX, y: point.y - clipLayer.frame.minY)
        guard !textScaleUpdateScheduled else { return }
        textScaleUpdateScheduled = true
        DispatchQueue.main.asyncAfter(deadline: .now() + 1.0 / 60.0) { [weak self] in
            guard let self else { return }
            self.textScaleUpdateScheduled = false
            guard let scale = self.pendingTextScale else { return }
            self.pendingTextScale = nil
            self.setTextScale(scale, anchor: self.pendingTextScaleAnchor)
            self.host?.codeEditorTextScaleDidChange(self)
        }
    }

    /// The anchor is in clip coordinates; content under it stays in place.
    func setTextScale(_ scale: CGFloat, anchor: CGPoint? = nil) {
        let next = min(max(scale, Self.minimumTextScale), Self.maximumTextScale)
        guard next != textScale else { return }
        let anchor = anchor ?? CGPoint(x: paddingX, y: clipHeight - paddingTop)
        let contentX = (anchor.x - paddingX + scrollX) / textScale
        let contentY = (clipHeight - paddingTop + scrollY - anchor.y) / textScale
        textScale = next
        scrollX = contentX * next + paddingX - anchor.x
        scrollY = contentY * next - (clipHeight - paddingTop) + anchor.y
        clampScroll()
        updateDisplay()
    }

    // MARK: - Layout

    /// The frame is in the superlayer's coordinates.
    func layout(frame: CGRect) {
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        layer.frame = frame
        let bounds = layer.bounds
        toolbarLayer.frame = CGRect(x: 0, y: max(bounds.height - toolbarHeight, 0), width: bounds.width, height: toolbarHeight)
        toolbarDivider.frame = CGRect(x: 0, y: 0, width: bounds.width, height: 0.5)
        clipLayer.frame = CGRect(x: 0, y: 0, width: bounds.width, height: max(bounds.height - toolbarHeight, 1))
        surface.frame = clipLayer.bounds
        decorationLayer.frame = clipLayer.bounds
        surface.contentsScale = layer.contentsScale > 1 ? layer.contentsScale : 2
        CATransaction.commit()
        clampScroll()
        updateDisplay()
    }

    var textAreaFrame: CGRect { clipLayer.frame }

    var accessibilityControls: [AccessibilityControl] {
        func convert(_ rect: CGRect) -> CGRect { rect.offsetBy(dx: toolbarLayer.frame.minX, dy: toolbarLayer.frame.minY) }
        var controls: [AccessibilityControl] = []
        if !findButtonFrame.isEmpty { controls.append(AccessibilityControl(frame: convert(findButtonFrame), label: "Find")) }
        if !zoomOutFrame.isEmpty {
            controls.append(AccessibilityControl(frame: convert(zoomOutFrame), label: "Smaller text"))
            controls.append(AccessibilityControl(frame: convert(zoomResetFrame), label: "Text size \(Int((textScale * 100).rounded()))%. Reset to 100%."))
            controls.append(AccessibilityControl(frame: convert(zoomInFrame), label: "Larger text"))
        }
        for accessory in accessoryFrames {
            controls.append(AccessibilityControl(frame: convert(accessory.frame), label: accessory.title))
        }
        return controls
    }

    var findFieldFrame: CGRect? {
        guard findBar.isVisible else { return nil }
        return findBar.fieldFrameInSuperlayer.offsetBy(dx: toolbarLayer.frame.minX, dy: toolbarLayer.frame.minY)
    }

    var findQuery: String { findBar.query }

    /// The caret rectangle for the focused field, in `layer` coordinates.
    func textInputCaretRect() -> (fieldID: UUID, rect: CGRect)? {
        if isFindFocused {
            guard let caret = findBar.caretFrame else { return nil }
            return (findFieldID, caret.offsetBy(dx: toolbarLayer.frame.minX, dy: toolbarLayer.frame.minY))
        }
        guard isEditorFocused else { return nil }
        let caret = textLayout.caret(at: inputController.cursorPosition)
        let rect = CGRect(x: contentX(caret.offset), y: rowBottom(caret.row) - 1, width: 1, height: lineHeight + 2)
        return (fieldID, rect.offsetBy(dx: clipLayer.frame.minX, dy: clipLayer.frame.minY))
    }

    func updateDisplay() {
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        layer.backgroundColor = color(.textBackgroundColor)
        layer.borderWidth = isEditorFocused ? 1.5 : 1
        layer.borderColor = color(isEditorFocused ? .controlAccentColor : .separatorColor)
        toolbarLayer.backgroundColor = color(.controlBackgroundColor)
        toolbarDivider.backgroundColor = color(.separatorColor)
        surface.textColor = color(.textColor)
        surface.highlightColor = color(NSColor.controlAccentColor.withAlphaComponent(0.13))
        layoutToolbar()
        CATransaction.commit()
        updateViewport()
    }

    private func updateViewport() {
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        if textLayout.text != text {
            textLayout = CodeTextLayout(text: text)
        }
        surface.textLayout = textLayout
        surface.textScale = textScale
        surface.sourceHighlight = highlightedRange
        surface.textOrigin = CGPoint(x: paddingX - scrollX, y: clipHeight - paddingTop + scrollY)
        surface.updateVisibleTiles()
        CATransaction.commit()
        updateDecorations()
        updateCaret()
    }

    // MARK: - Geometry

    private var lineHeight: CGFloat { CodeTextLayout.lineHeight * textScale }
    private var clipHeight: CGFloat { clipLayer.bounds.height }

    private var maximumScrollY: CGFloat {
        max(CGFloat(textLayout.lines.count) * lineHeight + paddingTop + paddingBottom - clipHeight, 0)
    }

    private var maximumScrollX: CGFloat {
        max(textLayout.width * textScale + paddingX * 2 + 4 - clipLayer.bounds.width, 0)
    }

    private func clampScroll() {
        if textLayout.text != text { textLayout = CodeTextLayout(text: text) }
        scrollY = min(max(scrollY, 0), maximumScrollY)
        scrollX = min(max(scrollX, 0), maximumScrollX)
    }

    private func rowBottom(_ row: Int) -> CGFloat {
        clipHeight - paddingTop + scrollY - CGFloat(row + 1) * lineHeight
    }

    private func contentX(_ offset: CGFloat) -> CGFloat {
        paddingX - scrollX + offset * textScale
    }

    /// The point is in `layer` coordinates.
    private func characterIndex(at point: CGPoint) -> Int {
        let local = CGPoint(x: point.x - clipLayer.frame.minX, y: point.y - clipLayer.frame.minY)
        let row = Int(floor((clipHeight - paddingTop + scrollY - local.y) / lineHeight))
        let clampedRow = min(max(row, 0), max(textLayout.lines.count - 1, 0))
        if row < 0 { return textLayout.lines.first?.start ?? 0 }
        if row >= textLayout.lines.count { return text.count }
        return textLayout.characterIndex(row: clampedRow, offset: (local.x - paddingX + scrollX) / textScale)
    }

    private func reveal(_ range: Range<Int>) {
        guard clipHeight > 1 else { return }
        let start = textLayout.caret(at: range.lowerBound)
        let end = textLayout.caret(at: range.upperBound)
        let top = paddingTop + CGFloat(start.row) * lineHeight
        let bottom = paddingTop + CGFloat(end.row + 1) * lineHeight
        let margin = range.isEmpty ? min(lineHeight, clipHeight / 4) : min(lineHeight * 2, clipHeight / 4)
        if top < scrollY + margin || bottom > scrollY + clipHeight - margin {
            if range.isEmpty {
                scrollY = top < scrollY + margin ? top - margin : bottom - clipHeight + margin
            } else {
                scrollY = top - (clipHeight - (bottom - top)) / 2
            }
        }
        let left = paddingX + start.offset * textScale
        let right = paddingX + (end.row == start.row ? end.offset : start.offset) * textScale
        let width = clipLayer.bounds.width
        let horizontalMargin: CGFloat = 24
        if left < scrollX + horizontalMargin {
            scrollX = left - horizontalMargin
        } else if right > scrollX + width - horizontalMargin {
            scrollX = right - width + horizontalMargin
        }
        clampScroll()
    }

    private func selectLine(containing index: Int) {
        let row = textLayout.caret(at: index).row
        guard textLayout.lines.indices.contains(row) else { return }
        let line = textLayout.lines[row]
        let upper = row + 1 < textLayout.lines.count ? line.end + 1 : line.end
        inputController.setCursorPosition(line.start, modifySelection: false, notifyDelegate: false)
        inputController.setCursorPosition(upper, modifySelection: true)
    }

    // MARK: - Drawing

    private func updateDecorations() {
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        defer { CATransaction.commit() }
        decorationLayer.sublayers = nil
        let visible = textLayout.visibleRows(top: clipHeight - paddingTop + scrollY, height: clipHeight, scale: textScale)
        let rows = max(visible.lowerBound - 1, 0)..<min(visible.upperBound + 1, textLayout.lines.count)

        if text.isEmpty, !placeholder.isEmpty {
            let placeholderLayer = CATextLayer()
            placeholderLayer.contentsScale = surface.contentsScale
            placeholderLayer.font = CodeTextLayout.font
            placeholderLayer.fontSize = CodeTextLayout.font.pointSize * textScale
            placeholderLayer.foregroundColor = color(.placeholderTextColor)
            placeholderLayer.string = placeholder
            let lines = max(placeholder.split(separator: "\n", omittingEmptySubsequences: false).count, 1)
            placeholderLayer.frame = CGRect(x: contentX(0), y: rowBottom(lines - 1),
                                            width: max(clipLayer.bounds.width - paddingX * 2, 1),
                                            height: CGFloat(lines) * lineHeight)
            decorationLayer.addSublayer(placeholderLayer)
        }

        if findBar.isVisible, !findBar.query.isEmpty, !findBar.matches.isEmpty, !rows.isEmpty {
            let lower = textLayout.lines[rows.lowerBound].start
            let upper = textLayout.lines[rows.upperBound - 1].end
            let current = isEditorFocused ? nil : retainedSelection
            let dark = usesDarkAppearance
            let matchColor = color(NSColor.systemYellow.withAlphaComponent(dark ? 0.32 : 0.42))
            let currentColor = color(NSColor.systemOrange.withAlphaComponent(dark ? 0.55 : 0.6))
            let matches = findBar.matches
            var index = firstIndex(in: matches) { $0.upperBound > lower }
            while index < matches.count, matches[index].lowerBound <= upper {
                let match = matches[index]
                index += 1
                addRangeHighlights(match, color: match == current ? currentColor : matchColor, cornerRadius: 3, inset: 1)
            }
        }

        let selection = self.selection
        if !selection.isEmpty, isEditorFocused || !findBar.isVisible || !findBar.matches.contains(selection) {
            let selectionColor = isEditorFocused && isActive
                ? color(NSColor.selectedTextBackgroundColor.withAlphaComponent(0.65))
                : color(.unemphasizedSelectedTextBackgroundColor)
            addRangeHighlights(selection, color: selectionColor, cornerRadius: 0, inset: 0, rows: rows)
        }
    }

    private func addRangeHighlights(_ range: Range<Int>, color: CGColor, cornerRadius: CGFloat, inset: CGFloat, rows: Range<Int>? = nil) {
        let start = textLayout.caret(at: range.lowerBound)
        let end = textLayout.caret(at: range.upperBound)
        let first = max(start.row, rows?.lowerBound ?? start.row)
        let last = min(end.row, (rows?.upperBound ?? end.row + 1) - 1)
        guard first <= last else { return }
        for row in first...last {
            let line = textLayout.lines[row]
            let leftOffset = row == start.row ? start.offset : 0
            let rightOffset = row == end.row ? end.offset : line.width + 6
            let highlight = CALayer()
            highlight.frame = CGRect(x: contentX(leftOffset) - inset,
                                     y: rowBottom(row) - 1,
                                     width: max((rightOffset - leftOffset) * textScale, 1) + inset * 2,
                                     height: lineHeight + 2)
            highlight.backgroundColor = color
            highlight.cornerRadius = cornerRadius
            decorationLayer.addSublayer(highlight)
        }
    }

    private func firstIndex(in ranges: [Range<Int>], where predicate: (Range<Int>) -> Bool) -> Int {
        var low = 0
        var high = ranges.count
        while low < high {
            let middle = (low + high) / 2
            if predicate(ranges[middle]) { high = middle } else { low = middle + 1 }
        }
        return low
    }

    private func updateCaret() {
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        defer { CATransaction.commit() }
        let visible = isEditorFocused && isActive && !inputController.hasSelection
        caretLayer.isHidden = !visible
        guard visible else {
            caretLayer.removeAnimation(forKey: "blink")
            return
        }
        let caret = textLayout.caret(at: inputController.cursorPosition)
        caretLayer.frame = CGRect(x: contentX(caret.offset), y: rowBottom(caret.row) - 1, width: 1, height: lineHeight + 2)
        caretLayer.backgroundColor = color(.textColor)
        let blink = CAKeyframeAnimation(keyPath: "opacity")
        blink.values = [1, 1, 0, 0]
        blink.keyTimes = [0, 0.5, 0.5, 1]
        blink.duration = 1.1
        blink.repeatCount = .infinity
        blink.beginTime = CACurrentMediaTime() + 0.4
        blink.calculationMode = .discrete
        caretLayer.add(blink, forKey: "blink")
    }

    private func layoutToolbar() {
        toolbarLayer.sublayers?.filter { $0 !== toolbarDivider && $0 !== findBar.layer }.forEach { $0.removeFromSuperlayer() }
        findButtonFrame = .zero
        zoomOutFrame = .zero
        zoomResetFrame = .zero
        zoomInFrame = .zero
        accessoryFrames = []
        let width = toolbarLayer.bounds.width
        let height = toolbarLayer.bounds.height
        let accent = color(.controlAccentColor)

        let zoomWidth: CGFloat = 28 + 4 + 50 + 4 + 28
        var zoomX = width - zoomWidth - 8
        if !findBar.isVisible {
            var right = zoomX - 8
            var placed: [(CGRect, Accessory)] = []
            for accessory in accessories.reversed() {
                let titleWidth = ceil((accessory.title as NSString).size(withAttributes: [.font: Self.toolbarFont]).width)
                let itemWidth = titleWidth + 34
                guard right - itemWidth > 96 else { break }
                placed.append((CGRect(x: right - itemWidth, y: 2, width: itemWidth, height: height - 4), accessory))
                right -= itemWidth + 6
            }
            for (frame, accessory) in placed {
                addSymbol(accessory.symbolName, color: accent, frame: CGRect(x: frame.minX + 4, y: (height - 22) / 2, width: 22, height: 22))
                addLabel(accessory.title, color: accent, frame: CGRect(x: frame.minX + 30, y: (height - 16) / 2, width: frame.width - 30, height: 16))
                accessoryFrames.append((frame, accessory.identifier, accessory.title))
            }
        }
        if zoomX < 90 { zoomX = width - zoomWidth - 4 }
        let buttonHeight: CGFloat = 24
        let buttonY = (height - buttonHeight) / 2
        zoomOutFrame = CGRect(x: zoomX, y: buttonY, width: 28, height: buttonHeight)
        zoomResetFrame = CGRect(x: zoomOutFrame.maxX + 4, y: buttonY, width: 50, height: buttonHeight)
        zoomInFrame = CGRect(x: zoomResetFrame.maxX + 4, y: buttonY, width: 28, height: buttonHeight)
        addButton("A−", frame: zoomOutFrame, enabled: textScale > Self.minimumTextScale)
        addButton("\(Int((textScale * 100).rounded()))%", frame: zoomResetFrame, enabled: true)
        addButton("A+", frame: zoomInFrame, enabled: textScale < Self.maximumTextScale)

        if findBar.isVisible {
            findBar.showsCaret = true
            findBar.layout(frame: CGRect(x: 8, y: 0, width: max(min(zoomX - 16, 600), 1), height: height),
                           resolve: { [unowned self] in self.color($0) },
                           isActive: isActive)
            if findBar.layer.superlayer !== toolbarLayer { toolbarLayer.addSublayer(findBar.layer) }
        } else {
            findBar.layer.removeFromSuperlayer()
            findButtonFrame = CGRect(x: 6, y: 2, width: 64, height: height - 4)
            addSymbol("magnifyingglass", color: accent, frame: CGRect(x: 10, y: (height - 22) / 2, width: 22, height: 22))
            addLabel("Find", color: accent, frame: CGRect(x: 36, y: (height - 16) / 2, width: 34, height: 16))
        }
    }

    private static let toolbarFont = NSFont.systemFont(ofSize: 11, weight: .medium)

    private func addLabel(_ title: String, color: CGColor, frame: CGRect) {
        let label = CATextLayer()
        label.contentsScale = surface.contentsScale
        label.font = Self.toolbarFont
        label.fontSize = Self.toolbarFont.pointSize
        label.foregroundColor = color
        label.string = title
        label.truncationMode = .end
        label.frame = frame
        toolbarLayer.addSublayer(label)
    }

    private func addButton(_ title: String, frame: CGRect, enabled: Bool) {
        let button = CALayer()
        button.frame = frame
        button.cornerRadius = 5
        button.borderWidth = 1
        button.borderColor = color(.separatorColor)
        button.backgroundColor = color(.textBackgroundColor)
        button.opacity = enabled ? 1 : 0.45
        let label = CATextLayer()
        label.contentsScale = surface.contentsScale
        let font = NSFont.monospacedDigitSystemFont(ofSize: 11, weight: .medium)
        label.font = font
        label.fontSize = font.pointSize
        label.foregroundColor = color(.labelColor)
        label.alignmentMode = .center
        label.string = title
        label.frame = CGRect(x: 0, y: (frame.height - 15) / 2, width: frame.width, height: 15)
        button.addSublayer(label)
        toolbarLayer.addSublayer(button)
    }

    private func addSymbol(_ name: String, color: CGColor, frame: CGRect) {
        let symbol = CALayer()
        symbol.frame = frame
        symbol.contentsGravity = .center
        symbol.contentsScale = surface.contentsScale
        symbol.contents = Self.symbolImage(name, color: color, pointSize: 13, scale: surface.contentsScale)
        toolbarLayer.addSublayer(symbol)
    }

    private static var symbolCache: [String: CGImage] = [:]

    private static func symbolImage(_ name: String, color: CGColor, pointSize: CGFloat, scale: CGFloat) -> CGImage? {
        let key = "\(name)|\(color.components ?? [])|\(pointSize)|\(scale)"
        if let cached = symbolCache[key] { return cached }
        guard let symbol = NSImage(systemSymbolName: name, accessibilityDescription: nil)?
            .withSymbolConfiguration(.init(pointSize: pointSize, weight: .medium)) else { return nil }
        let size = symbol.size
        let pixelWidth = Int(ceil(size.width * scale))
        let pixelHeight = Int(ceil(size.height * scale))
        guard pixelWidth > 0, pixelHeight > 0,
              let context = CGContext(data: nil, width: pixelWidth, height: pixelHeight, bitsPerComponent: 8, bytesPerRow: 0,
                                      space: CGColorSpaceCreateDeviceRGB(),
                                      bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue) else { return nil }
        context.scaleBy(x: scale, y: scale)
        NSGraphicsContext.saveGraphicsState()
        NSGraphicsContext.current = NSGraphicsContext(cgContext: context, flipped: false)
        symbol.draw(in: CGRect(origin: .zero, size: size))
        NSGraphicsContext.restoreGraphicsState()
        context.setBlendMode(.sourceAtop)
        context.setFillColor(color)
        context.fill(CGRect(origin: .zero, size: size))
        let image = context.makeImage()
        symbolCache[key] = image
        return image
    }

    private func handleToolbarClick(at point: CGPoint, clickCount: Int, modifierFlags: NSEvent.ModifierFlags, layerPoint: CGPoint) {
        if let hit = findBar.hit(at: point) {
            switch hit {
            case .field(let index):
                let wasFocused = isFindFocused
                focusFindField()
                if clickCount >= 2 {
                    findBar.inputController.selectAll()
                } else {
                    findBar.inputController.setCursorPosition(index, modifySelection: modifierFlags.contains(.shift) && wasFocused)
                }
            case .previous:
                findBar.findNext(backward: true)
            case .next:
                findBar.findNext()
            case .done:
                closeFind()
            }
            return
        }
        if findButtonFrame.contains(point) {
            showFind(seedingFromSelection: true)
        } else if zoomOutFrame.contains(point) {
            setTextScale((textScale * 10 - 1).rounded() / 10)
            host?.codeEditorTextScaleDidChange(self)
        } else if zoomResetFrame.contains(point) {
            setTextScale(1)
            host?.codeEditorTextScaleDidChange(self)
        } else if zoomInFrame.contains(point) {
            setTextScale((textScale * 10 + 1).rounded() / 10)
            host?.codeEditorTextScaleDidChange(self)
        } else if let accessory = accessoryFrames.first(where: { $0.frame.contains(point) }) {
            host?.codeEditor(self, didActivateAccessory: accessory.identifier, at: layerPoint)
        }
    }

    // MARK: - Accessibility

    var accessibilitySelectedRange: NSRange? {
        guard isEditorFocused else { return nil }
        let range = selection
        let start = textLayout.utf16Offset(forCharacterIndex: range.lowerBound)
        return NSRange(location: start, length: textLayout.utf16Offset(forCharacterIndex: range.upperBound) - start)
    }

    func setAccessibilitySelectedRange(_ range: NSRange) {
        guard OuterframeAccessibilityTextRange.isValid(range, in: text) else { return }
        let lower = textLayout.characterIndex(forUTF16Offset: range.location)
        let upper = textLayout.characterIndex(forUTF16Offset: NSMaxRange(range))
        if !isEditorFocused { focus() }
        setSelection(lower..<upper)
    }

    /// Points and frames are in `layer` coordinates.
    func accessibilityTextResult(query: OuterframeAccessibilityTextQuery, range: NSRange, point: CGPoint) -> OuterframeAccessibilityTextResult? {
        let lines = textLayout.lines
        let length = text.utf16.count
        func lineFrame(_ row: Int) -> CGRect {
            CGRect(x: contentX(0), y: rowBottom(row), width: max(lines[row].width * textScale, 1), height: lineHeight)
                .offsetBy(dx: clipLayer.frame.minX, dy: clipLayer.frame.minY)
        }
        func row(forUTF16 offset: Int) -> Int? {
            lines.indices.last { lines[$0].utf16Start <= offset }
        }
        switch query {
        case .rangeForLine:
            guard lines.indices.contains(range.location) else { return nil }
            let line = lines[range.location]
            let end = range.location + 1 < lines.count ? lines[range.location + 1].utf16Start : length
            return OuterframeAccessibilityTextResult(range: NSRange(location: line.utf16Start, length: end - line.utf16Start), index: range.location)
        case .lineForIndex:
            guard OuterframeAccessibilityTextRange.isValid(NSRange(location: range.location, length: 0), in: text),
                  let row = row(forUTF16: range.location) else { return nil }
            return OuterframeAccessibilityTextResult(index: row)
        case .visibleRange:
            let visible = textLayout.visibleRows(top: clipHeight - paddingTop + scrollY, height: clipHeight, scale: textScale)
            guard !visible.isEmpty else { return nil }
            let first = lines[visible.lowerBound]
            let last = lines[visible.upperBound - 1]
            return OuterframeAccessibilityTextResult(range: NSRange(location: first.utf16Start,
                                                                    length: last.utf16Start + last.utf16Length - first.utf16Start))
        case .rangeForPosition:
            guard textAreaFrame.contains(point) else { return nil }
            let index = characterIndex(at: point)
            let offset = textLayout.utf16Offset(forCharacterIndex: index)
            let characterRange = offset < length ? (text as NSString).rangeOfComposedCharacterSequence(at: offset) : NSRange(location: offset, length: 0)
            return OuterframeAccessibilityTextResult(range: characterRange)
        case .frameForRange:
            guard OuterframeAccessibilityTextRange.isValid(range, in: text), !lines.isEmpty else { return nil }
            var frame = CGRect.null
            let firstRow = row(forUTF16: range.location) ?? 0
            let lastRow = row(forUTF16: NSMaxRange(range)) ?? firstRow
            for row in firstRow...max(lastRow, firstRow) {
                let line = lines[row]
                let start = max(range.location, line.utf16Start) - line.utf16Start
                let end = min(NSMaxRange(range), line.utf16Start + line.utf16Length) - line.utf16Start
                guard end >= start else { continue }
                let x1 = CTLineGetOffsetForStringIndex(line.shaped, start, nil) * textScale
                let x2 = CTLineGetOffsetForStringIndex(line.shaped, end, nil) * textScale
                let rowFrame = lineFrame(row)
                frame = frame.union(CGRect(x: rowFrame.minX + min(x1, x2), y: rowFrame.minY, width: max(1, abs(x2 - x1)), height: rowFrame.height))
            }
            guard !frame.isNull else { return nil }
            return OuterframeAccessibilityTextResult(range: range, frame: frame)
        }
    }

    // MARK: - Helpers

    private var usesDarkAppearance: Bool {
        let background = color(.textBackgroundColor)
        guard let components = NSColor(cgColor: background)?.usingColorSpace(.deviceRGB) else { return false }
        return components.brightnessComponent < 0.5
    }

    private func color(_ color: NSColor) -> CGColor {
        host?.codeEditor(self, resolvedColor: color) ?? color.cgColor
    }

    private func clamped(_ range: Range<Int>, count: Int) -> Range<Int> {
        let lower = min(max(range.lowerBound, 0), count)
        return lower..<min(max(range.upperBound, lower), count)
    }

    static func cleanText(_ text: String) -> String {
        let normalized = text.replacingOccurrences(of: "\r\n", with: "\n").replacingOccurrences(of: "\r", with: "\n")
        return normalized.filter { character in
            character == "\n" || character == "\t" ||
                character.unicodeScalars.allSatisfy { $0.value >= 0x20 && $0.value != 0x7f }
        }
    }

    static func cleanSingleLine(_ text: String) -> String {
        text.filter { character in
            !character.isNewline && character.unicodeScalars.allSatisfy { $0.value >= 0x20 && $0.value != 0x7f }
        }
    }

    private func handleStateChange() {
        if isEditorFocused, text != lastText || inputController.cursorPosition != lastCursor {
            let cursor = inputController.cursorPosition
            reveal(cursor..<cursor)
        }
        lastCursor = inputController.cursorPosition
        updateDisplay()
        host?.codeEditorStateDidChange(self)
    }

    // MARK: - SingleLineTextInputControllerDelegate

    func textInputControllerDidChangeState() {
        guard !isSynchronizing else { return }
        if isFindFocused {
            findBar.queryDidChange()
        }
        let textChanged = text != lastText
        if textChanged {
            retainedSelection = nil
            findBar.searchTextDidChange()
        }
        handleStateChange()
        if textChanged {
            lastText = text
            host?.codeEditorTextDidChange(self)
        }
    }
}

extension CodeEditor: TextFindBarHost {
    var findBarSearchText: String { text }

    var findBarSelection: Range<Int> { selection }

    func findBar(select range: Range<Int>) {
        if isEditorFocused {
            isSynchronizing = true
            inputController.setCursorPosition(range.lowerBound, modifySelection: false, notifyDelegate: false)
            inputController.setCursorPosition(range.upperBound, modifySelection: !range.isEmpty, notifyDelegate: false)
            isSynchronizing = false
            lastCursor = inputController.cursorPosition
        } else {
            retainedSelection = range
        }
        reveal(range)
    }

    func findBarDidChange() {
        updateDisplay()
        host?.codeEditorStateDidChange(self)
    }
}

final class CodeTextLayout {
    struct Line {
        let text: String
        let start: Int
        let end: Int
        let utf16Start: Int
        let utf16Length: Int
        let shaped: CTLine
        let ascent: CGFloat
        let width: CGFloat
    }

    nonisolated(unsafe) static let font = NSFont.monospacedSystemFont(ofSize: 12, weight: .regular)
    static let lineHeight: CGFloat = 16

    let text: String
    let lines: [Line]
    let width: CGFloat

    init(text: String) {
        self.text = text
        var lines: [Line] = []
        var start = 0
        var utf16Start = 0
        var width: CGFloat = 0
        for part in text.split(separator: "\n", omittingEmptySubsequences: false) {
            let value = String(part)
            let shaped = CTLineCreateWithAttributedString(NSAttributedString(string: value, attributes: [
                .font: Self.font,
                NSAttributedString.Key(kCTForegroundColorFromContextAttributeName as String): true
            ]))
            var ascent: CGFloat = 0
            let lineWidth = CGFloat(CTLineGetTypographicBounds(shaped, &ascent, nil, nil))
            width = max(width, lineWidth)
            let end = start + value.count
            let utf16Length = value.utf16.count
            lines.append(Line(text: value, start: start, end: end, utf16Start: utf16Start, utf16Length: utf16Length,
                              shaped: shaped, ascent: ascent, width: lineWidth))
            start = end + 1
            utf16Start += utf16Length + 1
        }
        self.lines = lines
        self.width = width
    }

    private var cachedCaretPosition: Int?
    private var cachedCaret: (row: Int, offset: CGFloat) = (0, 0)

    func row(at position: Int) -> Int {
        var lower = 0
        var upper = lines.count
        while lower < upper {
            let middle = (lower + upper) / 2
            if lines[middle].start <= position { lower = middle + 1 } else { upper = middle }
        }
        return max(lower - 1, 0)
    }

    func caret(at position: Int) -> (row: Int, offset: CGFloat) {
        if cachedCaretPosition == position { return cachedCaret }
        let row = row(at: position)
        guard lines.indices.contains(row) else { return (0, 0) }
        let line = lines[row]
        let character = min(max(position - line.start, 0), line.end - line.start)
        let utf16Index = line.text.prefix(character).utf16.count
        var secondary: CGFloat = 0
        let primary = CTLineGetOffsetForStringIndex(line.shaped, utf16Index, &secondary)
        let offset = max(primary, secondary)
        cachedCaretPosition = position
        cachedCaret = (row, offset.isFinite ? max(offset, 0) : 0)
        return cachedCaret
    }

    func characterIndex(row: Int, offset: CGFloat) -> Int {
        guard lines.indices.contains(row) else { return 0 }
        let line = lines[row]
        guard offset > 0 else { return line.start }
        let utf16 = CTLineGetStringIndexForPosition(line.shaped, CGPoint(x: offset, y: 0))
        guard utf16 != kCFNotFound else { return line.end }
        var count = 0
        var consumed = 0
        for character in line.text {
            if consumed >= utf16 { break }
            consumed += character.utf16.count
            count += 1
        }
        return line.start + count
    }

    func utf16Offset(forCharacterIndex index: Int) -> Int {
        let row = row(at: index)
        guard lines.indices.contains(row) else { return 0 }
        let line = lines[row]
        return line.utf16Start + line.text.prefix(min(max(index - line.start, 0), line.end - line.start)).utf16.count
    }

    func characterIndex(forUTF16Offset offset: Int) -> Int {
        guard let row = lines.indices.last(where: { lines[$0].utf16Start <= offset }) else { return 0 }
        let line = lines[row]
        var count = 0
        var consumed = 0
        for character in line.text {
            if line.utf16Start + consumed >= offset { break }
            consumed += character.utf16.count
            count += 1
        }
        return line.start + count
    }

    func visibleRows(top: CGFloat, height: CGFloat, scale: CGFloat) -> Range<Int> {
        let lineHeight = Self.lineHeight * scale
        let first = min(max(Int(floor((top - height) / lineHeight)), 0), lines.count)
        let end = min(max(Int(ceil(top / lineHeight)), first), lines.count)
        return first..<end
    }
}

private final class CodeTextTileLayer: CALayer {
    var line: CodeTextLayout.Line?
    var textScale: CGFloat = 1
    var horizontalOffset: CGFloat = 0
    var textColor = CGColor(gray: 0, alpha: 1)

    override init() {
        super.init()
        contentsScale = 2
    }

    override init(layer: Any) {
        super.init(layer: layer)
        if let layer = layer as? CodeTextTileLayer {
            line = layer.line
            textScale = layer.textScale
            horizontalOffset = layer.horizontalOffset
            textColor = layer.textColor
        }
    }

    required init?(coder: NSCoder) {
        super.init(coder: coder)
    }

    override func action(forKey event: String) -> CAAction? { nil }

    override func draw(in context: CGContext) {
        guard let line else { return }
        context.saveGState()
        context.clip(to: bounds)
        context.setFillColor(textColor)
        context.textMatrix = .identity
        context.translateBy(x: -horizontalOffset, y: bounds.height - line.ascent * textScale)
        context.scaleBy(x: textScale, y: textScale)
        context.textPosition = .zero
        CTLineDraw(line.shaped, context)
        context.restoreGState()
    }
}

private final class CodeTextSurfaceLayer: CALayer {
    struct TileKey: Hashable {
        let row: Int
        let column: Int
    }

    var textLayout: CodeTextLayout?
    var textOrigin = CGPoint.zero
    var textScale: CGFloat = 1
    var textColor = CGColor(gray: 0, alpha: 1)
    var sourceHighlight: Range<Int>?
    var highlightColor = CGColor(gray: 0.5, alpha: 0.13)
    private var tiles: [TileKey: CodeTextTileLayer] = [:]
    private var highlightedRows: [Int: CALayer] = [:]
    private var renderedLayout: CodeTextLayout?
    private var renderedScale: CGFloat = 0
    private var renderedContentsScale: CGFloat = 0
    private var renderedColor: CGColor?
    private let tileWidth: CGFloat = 512

    override init() {
        super.init()
        contentsScale = 2
        masksToBounds = true
    }

    override init(layer: Any) {
        super.init(layer: layer)
    }

    required init?(coder: NSCoder) {
        super.init(coder: coder)
    }

    override func action(forKey event: String) -> CAAction? { nil }

    func discardTiles() {
        for tile in tiles.values {
            tile.removeFromSuperlayer()
            tile.contents = nil
        }
        tiles.removeAll()
        for highlight in highlightedRows.values { highlight.removeFromSuperlayer() }
        highlightedRows.removeAll()
        renderedLayout = nil
    }

    func updateVisibleTiles() {
        guard let textLayout, bounds.width > 0, bounds.height > 0 else {
            discardTiles()
            return
        }
        if renderedLayout !== textLayout || renderedScale != textScale ||
            renderedContentsScale != contentsScale || renderedColor != textColor {
            discardTiles()
            renderedLayout = textLayout
            renderedScale = textScale
            renderedContentsScale = contentsScale
            renderedColor = textColor
        }
        let lineHeight = CodeTextLayout.lineHeight * textScale
        let visible = textLayout.visibleRows(top: textOrigin.y, height: bounds.height, scale: textScale)
        let rows = max(visible.lowerBound - 2, 0)..<min(visible.upperBound + 2, textLayout.lines.count)
        let firstColumn = max(Int(floor(-textOrigin.x / tileWidth)) - 1, 0)
        let lastColumn = max(Int(floor((bounds.width - textOrigin.x) / tileWidth)) + 1, firstColumn)
        var required: Set<TileKey> = []
        var requiredHighlights: Set<Int> = []
        for row in rows {
            let line = textLayout.lines[row]
            let bottom = textOrigin.y - CGFloat(row + 1) * lineHeight
            if let sourceHighlight, line.end >= sourceHighlight.lowerBound, line.start < sourceHighlight.upperBound {
                requiredHighlights.insert(row)
                let highlight = highlightedRows[row] ?? CALayer()
                highlight.frame = CGRect(x: 0, y: bottom, width: bounds.width, height: lineHeight)
                highlight.backgroundColor = highlightColor
                if highlightedRows[row] == nil {
                    insertSublayer(highlight, at: 0)
                    highlightedRows[row] = highlight
                }
            }
            let width = line.width * textScale + 4
            guard !line.text.isEmpty else { continue }
            for column in firstColumn...lastColumn {
                let offset = CGFloat(column) * tileWidth
                guard offset < width else { continue }
                let key = TileKey(row: row, column: column)
                required.insert(key)
                let tile: CodeTextTileLayer
                if let cached = tiles[key] {
                    tile = cached
                } else {
                    tile = CodeTextTileLayer()
                    tile.line = line
                    tile.textScale = textScale
                    tile.horizontalOffset = offset
                    tile.textColor = textColor
                    tile.contentsScale = contentsScale
                    tiles[key] = tile
                    addSublayer(tile)
                    tile.setNeedsDisplay()
                }
                tile.frame = CGRect(x: textOrigin.x + offset, y: bottom,
                                    width: min(tileWidth, width - offset), height: lineHeight)
            }
        }
        for key in Array(tiles.keys) where !required.contains(key) {
            if let tile = tiles.removeValue(forKey: key) {
                tile.removeFromSuperlayer()
                tile.contents = nil
            }
        }
        for row in Array(highlightedRows.keys) where !requiredHighlights.contains(row) {
            highlightedRows.removeValue(forKey: row)?.removeFromSuperlayer()
        }
    }
}
