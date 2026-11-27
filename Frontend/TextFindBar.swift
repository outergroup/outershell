import AppKit
import QuartzCore

@MainActor
protocol TextFindBarHost: AnyObject {
    /// The text being searched.
    var findBarSearchText: String { get }
    /// The host's current selection, or an empty range at the caret, in character indices.
    var findBarSelection: Range<Int> { get }
    /// Select the range in the searched text and scroll it into view.
    func findBar(select range: Range<Int>)
    /// The bar's visibility, query, matches or status changed.
    func findBarDidChange()
}

/// A CALayer-based find bar: a query field, previous/next buttons, a match count, and Done.
/// The host routes text input to `inputController`, forwards clicks via `hit(at:)`,
/// and draws match highlights from `matches`.
@MainActor
final class TextFindBar<InputDelegate: SingleLineTextInputControllerDelegate> {
    enum Hit {
        case field(characterIndex: Int)
        case previous
        case next
        case done
    }

    static var height: CGFloat { 28 }

    let layer = CALayer()
    let inputController: SingleLineTextInputController<InputDelegate>
    weak var host: (any TextFindBarHost)?
    var submitsBackward = false
    var showsCaret = true

    private(set) var isVisible = false
    private(set) var matches: [Range<Int>] = []
    private(set) var matchesQuery = ""
    private var matchesText = ""
    private var origin = 0..<0

    private let fieldLayer = CALayer()
    private let textLayer = CATextLayer()
    private let placeholderLayer = CATextLayer()
    private let selectionLayer = CALayer()
    private let markedUnderlineLayer = CALayer()
    private let caretLayer = CALayer()
    private let previousButtonLayer = CALayer()
    private let previousIconLayer = CAShapeLayer()
    private let nextButtonLayer = CALayer()
    private let nextIconLayer = CAShapeLayer()
    private let statusLayer = CATextLayer()
    private let doneButtonLayer = CALayer()
    private let doneTextLayer = CATextLayer()

    private var fieldFrame = CGRect.zero
    private var previousButtonFrame = CGRect.zero
    private var nextButtonFrame = CGRect.zero
    private var doneButtonFrame = CGRect.zero

    private let font = NSFont.systemFont(ofSize: 13, weight: .regular)
    private let statusFont = NSFont.monospacedDigitSystemFont(ofSize: 12, weight: .regular)
    private let caretBlinkKey = "blink"

    init(identifier: UUID, delegate: InputDelegate) {
        inputController = SingleLineTextInputController<InputDelegate>(identifier: identifier)
        inputController.delegate = delegate
        inputController.onSubmit = { [weak self] in
            guard let self else { return }
            self.findNext(backward: self.submitsBackward)
        }
        configureLayers()
    }

    var query: String { inputController.text }

    // MARK: - Workflow

    func open(seedingFromSelection: Bool) {
        guard let host else { return }
        if !inputController.isFocused {
            origin = host.findBarSelection
        }
        isVisible = true
        if seedingFromSelection, let seed = seedFromSelection() {
            inputController.setText(seed)
        }
        inputController.focus(selectAll: true)
        if query != matchesQuery || matchesText != host.findBarSearchText || currentMatchIndex() == nil {
            searchFromOrigin()
        }
        host.findBarDidChange()
    }

    func close() {
        guard isVisible else { return }
        inputController.blur()
        isVisible = false
        host?.findBarDidChange()
    }

    /// Hides the bar without notifying the host.
    func reset() {
        inputController.blur()
        isVisible = false
        layer.isHidden = true
    }

    func findNext(backward: Bool = false) {
        guard let host else { return }
        guard !query.isEmpty else {
            open(seedingFromSelection: false)
            return
        }
        recomputeMatches()
        guard !matches.isEmpty else {
            NSSound.beep()
            host.findBarDidChange()
            return
        }
        let selection = host.findBarSelection
        let index: Int
        if let current = currentMatchIndex() {
            index = (current + (backward ? -1 : 1) + matches.count) % matches.count
        } else if backward {
            index = matches.lastIndex { $0.lowerBound < selection.lowerBound } ?? (matches.count - 1)
        } else {
            index = matches.firstIndex { $0.lowerBound >= selection.upperBound } ?? 0
        }
        origin = matches[index]
        host.findBar(select: matches[index])
        host.findBarDidChange()
    }

    func useSelectionForFind() {
        guard let host else { return }
        if let seed = seedFromSelection() {
            inputController.setText(seed)
        }
        if isVisible {
            origin = host.findBarSelection
            searchFromOrigin()
        } else {
            recomputeMatches()
        }
        host.findBarDidChange()
    }

    /// Call after the find field's text changes.
    func queryDidChange() {
        guard isVisible, query != matchesQuery else { return }
        searchFromOrigin()
        host?.findBarDidChange()
    }

    /// Call after the searched text changes.
    func searchTextDidChange() {
        guard isVisible, !query.isEmpty, let host, matchesText != host.findBarSearchText else { return }
        recomputeMatches()
    }

    func performCommand(_ command: String) {
        switch command {
        case "cancelOperation":
            close()
        case "findNext":
            findNext()
        case "findPrevious":
            findNext(backward: true)
        default:
            inputController.performCommand(command)
        }
    }

    func currentMatchIndex() -> Int? {
        guard let host, matchesQuery == query, matchesText == host.findBarSearchText else { return nil }
        let selection = host.findBarSelection
        guard !selection.isEmpty else { return nil }
        var low = 0
        var high = matches.count
        while low < high {
            let middle = (low + high) / 2
            if matches[middle].lowerBound < selection.lowerBound { low = middle + 1 } else { high = middle }
        }
        guard matches.indices.contains(low), matches[low] == selection else { return nil }
        return low
    }

    var statusText: String {
        if query.isEmpty {
            return ""
        } else if let index = currentMatchIndex() {
            return "\(index + 1) of \(matches.count)"
        } else if !matches.isEmpty {
            return matches.count == 1 ? "1 match" : "\(matches.count) matches"
        } else {
            return "No results"
        }
    }

    private func seedFromSelection() -> String? {
        guard let host else { return nil }
        let selection = host.findBarSelection
        let text = host.findBarSearchText
        guard !selection.isEmpty, selection.upperBound <= text.count else { return nil }
        let lower = text.index(text.startIndex, offsetBy: selection.lowerBound)
        let upper = text.index(lower, offsetBy: selection.count)
        let selected = String(text[lower..<upper])
        guard selected.rangeOfCharacter(from: .newlines) == nil else { return nil }
        return selected
    }

    private func searchFromOrigin() {
        guard let host else { return }
        recomputeMatches()
        if let index = matches.firstIndex(where: { $0.lowerBound >= origin.lowerBound }) ?? (matches.isEmpty ? nil : 0) {
            host.findBar(select: matches[index])
        } else {
            let count = host.findBarSearchText.count
            host.findBar(select: min(origin.lowerBound, count)..<min(origin.upperBound, count))
        }
    }

    private func recomputeMatches() {
        let text = host?.findBarSearchText ?? ""
        matchesText = text
        matchesQuery = query
        matches = Self.matches(of: query, in: text)
    }

    static func matches(of query: String, in text: String) -> [Range<Int>] {
        guard !query.isEmpty, !text.isEmpty else { return [] }
        let haystack = text as NSString
        var found: [NSRange] = []
        var searchRange = NSRange(location: 0, length: haystack.length)
        while searchRange.length > 0 {
            let match = haystack.range(of: query, options: [.caseInsensitive, .diacriticInsensitive], range: searchRange)
            if match.location == NSNotFound || match.length == 0 { break }
            found.append(match)
            let nextLocation = NSMaxRange(match)
            searchRange = NSRange(location: nextLocation, length: haystack.length - nextLocation)
        }
        return characterRanges(for: found, in: text)
    }

    private static func characterRanges(for ranges: [NSRange], in text: String) -> [Range<Int>] {
        guard !ranges.isEmpty else { return [] }
        var boundaries: [Int] = []
        boundaries.reserveCapacity(ranges.count * 2)
        for range in ranges {
            boundaries.append(range.location)
            boundaries.append(NSMaxRange(range))
        }
        var characterBoundaries = Array(repeating: 0, count: boundaries.count)
        var next = 0
        var utf16Offset = 0
        var characterIndex = 0
        for character in text {
            while next < boundaries.count, boundaries[next] <= utf16Offset {
                characterBoundaries[next] = characterIndex
                next += 1
            }
            guard next < boundaries.count else { break }
            utf16Offset += character.utf16.count
            characterIndex += 1
        }
        while next < boundaries.count {
            characterBoundaries[next] = characterIndex
            next += 1
        }
        var result: [Range<Int>] = []
        result.reserveCapacity(ranges.count)
        for index in stride(from: 0, to: characterBoundaries.count, by: 2) {
            let lower = characterBoundaries[index]
            let upper = max(characterBoundaries[index + 1], lower)
            if let last = result.last, lower < last.upperBound { continue }
            if upper > lower { result.append(lower..<upper) }
        }
        return result
    }

    // MARK: - Layout and drawing

    /// Lays out the bar to fill `frame` (in the superlayer's coordinates) and redraws it.
    func layout(frame: CGRect, resolve: (NSColor) -> CGColor, isActive: Bool) {
        withoutAnimations {
            layer.frame = frame
            layer.isHidden = !isVisible
            let height = Self.height
            let y = max((frame.height - height) / 2, 0)
            let statusWidth = measuredStatusWidth()
            let doneWidth: CGFloat = 54
            let buttonSize: CGFloat = 26
            let buttonGap: CGFloat = 4
            fieldFrame = CGRect(x: 0, y: y,
                                width: max(frame.width - statusWidth - buttonSize * 2 - buttonGap - doneWidth - 24, 80),
                                height: height)
            previousButtonFrame = CGRect(x: fieldFrame.maxX + 6, y: y + 1, width: buttonSize, height: buttonSize)
            nextButtonFrame = CGRect(x: previousButtonFrame.maxX + buttonGap, y: y + 1, width: buttonSize, height: buttonSize)
            let statusFrame = CGRect(x: nextButtonFrame.maxX + 7, y: y + 6, width: statusWidth, height: 16)
            doneButtonFrame = CGRect(x: statusFrame.maxX + 7, y: y + 1, width: doneWidth, height: buttonSize)

            fieldLayer.frame = fieldFrame
            fieldLayer.backgroundColor = resolve(.textBackgroundColor)
            fieldLayer.borderColor = resolve(inputController.isFocused ? .keyboardFocusIndicatorColor : .separatorColor)
            fieldLayer.borderWidth = inputController.isFocused ? 1.5 : 1
            for (button, buttonFrame) in [(previousButtonLayer, previousButtonFrame),
                                          (nextButtonLayer, nextButtonFrame),
                                          (doneButtonLayer, doneButtonFrame)] {
                button.frame = buttonFrame
                button.backgroundColor = resolve(.controlBackgroundColor)
                button.borderColor = resolve(.separatorColor)
            }
            let iconColor = resolve(matches.isEmpty || query.isEmpty ? .tertiaryLabelColor : .secondaryLabelColor)
            previousIconLayer.frame = previousButtonLayer.bounds
            nextIconLayer.frame = nextButtonLayer.bounds
            previousIconLayer.path = chevronPath(in: previousButtonLayer.bounds, pointsLeft: true)
            nextIconLayer.path = chevronPath(in: nextButtonLayer.bounds, pointsLeft: false)
            previousIconLayer.strokeColor = iconColor
            nextIconLayer.strokeColor = iconColor
            statusLayer.frame = statusFrame
            statusLayer.foregroundColor = resolve(.secondaryLabelColor)
            statusLayer.string = statusText
            doneTextLayer.frame = CGRect(x: 6, y: 6, width: max(doneWidth - 12, 1), height: 16)
            doneTextLayer.foregroundColor = resolve(.labelColor)

            let textFrame = self.textFrame
            textLayer.frame = textFrame
            placeholderLayer.frame = textFrame
            textLayer.foregroundColor = resolve(.labelColor)
            placeholderLayer.foregroundColor = resolve(.placeholderTextColor)
            textLayer.string = inputController.text
            placeholderLayer.isHidden = !inputController.text.isEmpty

            selectionLayer.backgroundColor = resolve(.selectedTextBackgroundColor)
            if let range = inputController.selectionRange {
                let lower = textX(for: range.lowerBound)
                let upper = textX(for: range.upperBound)
                selectionLayer.frame = CGRect(x: textFrame.minX + min(lower, upper), y: textFrame.minY,
                                              width: max(abs(upper - lower), 1), height: textFrame.height)
                selectionLayer.isHidden = !inputController.isFocused
            } else {
                selectionLayer.isHidden = true
            }

            markedUnderlineLayer.backgroundColor = resolve(.keyboardFocusIndicatorColor)
            if let range = inputController.markedRange {
                let lower = textX(for: range.lowerBound)
                let upper = textX(for: range.upperBound)
                markedUnderlineLayer.frame = CGRect(x: textFrame.minX + min(lower, upper), y: textFrame.minY - 1,
                                                    width: max(abs(upper - lower), 1), height: 2)
                markedUnderlineLayer.isHidden = false
            } else {
                markedUnderlineLayer.isHidden = true
            }

            caretLayer.backgroundColor = resolve(.textColor)
            caretLayer.frame = CGRect(x: textFrame.minX + textX(for: inputController.cursorPosition),
                                      y: textFrame.minY, width: 1, height: textFrame.height)
            let caretVisible = isVisible && showsCaret && isActive && inputController.isFocused && !inputController.hasSelection
            caretLayer.isHidden = !caretVisible
            if caretVisible {
                let blink = CAKeyframeAnimation(keyPath: "opacity")
                blink.values = [1, 1, 0, 0]
                blink.keyTimes = [0, 0.5, 0.5, 1]
                blink.duration = 1.1
                blink.repeatCount = .infinity
                blink.beginTime = CACurrentMediaTime() + 0.4
                blink.calculationMode = .discrete
                caretLayer.add(blink, forKey: caretBlinkKey)
            } else {
                caretLayer.removeAnimation(forKey: caretBlinkKey)
            }
        }
    }

    /// The point is in the bar's superlayer coordinates.
    func hit(at point: CGPoint) -> Hit? {
        guard isVisible, layer.frame.contains(point) else { return nil }
        let local = CGPoint(x: point.x - layer.frame.minX, y: point.y - layer.frame.minY)
        if fieldFrame.insetBy(dx: 0, dy: -4).contains(local) {
            return .field(characterIndex: characterIndex(atX: local.x - fieldFrame.minX - textFrame.minX))
        }
        if previousButtonFrame.insetBy(dx: -2, dy: -4).contains(local) { return .previous }
        if nextButtonFrame.insetBy(dx: -2, dy: -4).contains(local) { return .next }
        if doneButtonFrame.insetBy(dx: -2, dy: -4).contains(local) { return .done }
        return nil
    }

    /// The caret rectangle in the bar's superlayer coordinates, for text input geometry.
    var caretFrame: CGRect? {
        guard isVisible, inputController.isFocused else { return nil }
        let textFrame = self.textFrame
        return CGRect(x: layer.frame.minX + fieldFrame.minX + textFrame.minX + textX(for: inputController.cursorPosition),
                      y: layer.frame.minY + fieldFrame.minY + textFrame.minY,
                      width: 1, height: textFrame.height)
    }

    /// The query field's frame in the bar's superlayer coordinates.
    var fieldFrameInSuperlayer: CGRect {
        fieldFrame.offsetBy(dx: layer.frame.minX, dy: layer.frame.minY)
    }

    private var textFrame: CGRect {
        CGRect(x: 9, y: 6, width: max(fieldFrame.width - 18, 1), height: 16)
    }

    private func measuredStatusWidth() -> CGFloat {
        let attributes: [NSAttributedString.Key: Any] = [.font: statusFont]
        let minimum = ("No results" as NSString).size(withAttributes: attributes).width
        let current = (statusText as NSString).size(withAttributes: attributes).width
        return ceil(max(minimum, current)) + 2
    }

    private func textX(for characterIndex: Int) -> CGFloat {
        let text = inputController.text
        let clamped = min(max(characterIndex, 0), text.count)
        let prefix = String(text.prefix(clamped)) as NSString
        return min(max(prefix.size(withAttributes: [.font: font]).width, 0), max(textFrame.width - 1, 0))
    }

    private func characterIndex(atX x: CGFloat) -> Int {
        let text = inputController.text
        guard x > 0, !text.isEmpty else { return 0 }
        var previousWidth: CGFloat = 0
        for index in 1...text.count {
            let width = (String(text.prefix(index)) as NSString).size(withAttributes: [.font: font]).width
            if x < (previousWidth + width) / 2 { return index - 1 }
            previousWidth = width
        }
        return text.count
    }

    private func chevronPath(in bounds: CGRect, pointsLeft: Bool) -> CGPath {
        let path = CGMutablePath()
        let midX = bounds.midX
        let midY = bounds.midY
        let halfHeight: CGFloat = 4.5
        let halfWidth: CGFloat = 2.5
        if pointsLeft {
            path.move(to: CGPoint(x: midX + halfWidth, y: midY + halfHeight))
            path.addLine(to: CGPoint(x: midX - halfWidth, y: midY))
            path.addLine(to: CGPoint(x: midX + halfWidth, y: midY - halfHeight))
        } else {
            path.move(to: CGPoint(x: midX - halfWidth, y: midY + halfHeight))
            path.addLine(to: CGPoint(x: midX + halfWidth, y: midY))
            path.addLine(to: CGPoint(x: midX - halfWidth, y: midY - halfHeight))
        }
        return path
    }

    private func configureLayers() {
        let scale = NSScreen.main?.backingScaleFactor ?? 2
        layer.isHidden = true
        layer.addSublayer(fieldLayer)
        layer.addSublayer(previousButtonLayer)
        layer.addSublayer(nextButtonLayer)
        layer.addSublayer(statusLayer)
        layer.addSublayer(doneButtonLayer)
        fieldLayer.cornerRadius = 6
        fieldLayer.masksToBounds = true
        fieldLayer.addSublayer(selectionLayer)
        fieldLayer.addSublayer(placeholderLayer)
        fieldLayer.addSublayer(textLayer)
        fieldLayer.addSublayer(markedUnderlineLayer)
        fieldLayer.addSublayer(caretLayer)
        selectionLayer.cornerRadius = 2
        selectionLayer.isHidden = true
        markedUnderlineLayer.isHidden = true
        caretLayer.isHidden = true
        for button in [previousButtonLayer, nextButtonLayer, doneButtonLayer] {
            button.cornerRadius = 5
            button.borderWidth = 1
            button.masksToBounds = true
        }
        for icon in [previousIconLayer, nextIconLayer] {
            icon.fillColor = nil
            icon.lineWidth = 1.6
            icon.lineCap = .round
            icon.lineJoin = .round
            icon.contentsScale = scale
        }
        previousButtonLayer.addSublayer(previousIconLayer)
        nextButtonLayer.addSublayer(nextIconLayer)
        doneButtonLayer.addSublayer(doneTextLayer)
        for text in [textLayer, placeholderLayer] {
            text.contentsScale = scale
            text.font = font
            text.fontSize = font.pointSize
            text.truncationMode = .end
            text.isWrapped = false
        }
        placeholderLayer.string = "Find"
        statusLayer.contentsScale = scale
        statusLayer.font = statusFont
        statusLayer.fontSize = statusFont.pointSize
        statusLayer.truncationMode = .end
        doneTextLayer.contentsScale = scale
        doneTextLayer.font = NSFont.systemFont(ofSize: 12, weight: .semibold)
        doneTextLayer.fontSize = 12
        doneTextLayer.alignmentMode = .center
        doneTextLayer.string = "Done"
    }

    private func withoutAnimations(_ body: () -> Void) {
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        body()
        CATransaction.commit()
    }
}
