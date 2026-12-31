import XCTest

/// Drives the iOS AUv3 example in a simulator. The editor belongs to the extension, so its frame comes from the host's
/// container and its effect is read from the host's parameter rows, which follow the extension's parameters.
/// tools/scripts/test_ios_auv3_vellum_simulator.py matches the PROOF lines.
final class EditorProof: XCTestCase {
    private let app = XCUIApplication(bundleIdentifier: "com.pulp.examples.sinesynth.host")

    override func setUp() {
        continueAfterFailure = false
        XCUIDevice.shared.orientation = .portrait
        app.launch()
    }

    func testDragInTheEditorChangesTheParameter() throws {
        let editor = try openEditor()
        try requireDrawn(editor, "editor-initial")

        let before = values()
        XCTAssertFalse(before.isEmpty, "PROOF-FAIL no-parameters: the host shows no parameter")
        let picture = pixels(of: editor)
        // Where a control is depends on the screen size, so the picture says it.
        let knobs = knobs(in: picture)
        let points = knobs.flatMap { $0 }
        print("PROOF-NOTE editor frame \(editor.frame), touches at \(points.map { "\($0.dx),\($0.dy)" })")
        var dragged = CGVector()
        for point in points {
            dragged = point
            let start = editor.coordinate(withNormalizedOffset: point)
            start.tap()
            start.press(forDuration: 0.1, thenDragTo: start.withOffset(CGVector(dx: 0, dy: -60)))
            if values() != before { break }
        }
        // The observer reports to the host asynchronously.
        let deadline = Date().addingTimeInterval(3)
        while values() == before && Date() < deadline { usleep(200_000) }
        save("editor-after-drag")
        let after = values()
        XCTAssertNotEqual(after, before, "PROOF-FAIL parameter-unchanged: \(before)")
        print("PROOF parameter-changed: \(before) -> \(after)")
        var wrong = whatDidNotRedraw(picture, pixels(of: editor), knobs, dragged)
        let redrawn = Date().addingTimeInterval(5)
        while wrong != nil && Date() < redrawn {
            usleep(200_000)
            wrong = whatDidNotRedraw(picture, pixels(of: editor), knobs, dragged)
        }
        XCTAssertNil(wrong, "PROOF-FAIL \(wrong ?? "")")
        print("PROOF editor-redrawn: the dragged knob changed and the other did not")
    }

    func testTheEditorComesBackAfterRotationAndBackground() throws {
        try requireDrawn(openEditor(), "editor-before-rotation")
        XCUIDevice.shared.orientation = .landscapeLeft
        sleep(3)
        try requireDrawn(openEditor(), "editor-landscape")
        XCUIDevice.shared.press(.home)
        sleep(3)
        app.activate()
        sleep(3)
        try requireDrawn(openEditor(), "editor-reopened")
    }

    // MARK: Helpers

    private func openEditor() throws -> XCUIElement {
        let editor = app.otherElements["auv3-editor-mounted"].firstMatch
        if !editor.waitForExistence(timeout: 90) {
            save("editor-missing")
            print(app.debugDescription)
            XCTFail("PROOF-FAIL editor-missing: the host mounted no editor")
        }
        return editor
    }

    /// Waits for a frame with content: a first frame can take a moment on a hosted Mac.
    private func requireDrawn(_ editor: XCUIElement, _ name: String) throws {
        let deadline = Date().addingTimeInterval(30)
        var missing = whatIsMissing(pixels(of: editor))
        while missing != nil && Date() < deadline {
            sleep(1)
            missing = whatIsMissing(pixels(of: editor))
        }
        save(name)
        XCTAssertNil(missing, "PROOF-FAIL \(missing ?? ""): \(name)")
        print("PROOF editor-drawn: \(name) fills its area, with its title, two knobs and their text")
    }

    private func values() -> [String] {
        app.staticTexts.matching(NSPredicate(format: "identifier BEGINSWITH 'parameter-value-'"))
            .allElementsBoundByIndex.map { "\($0.identifier)=\($0.label)" }
    }

    private struct Picture { var width = 0; var height = 0; var rgba: [UInt8] = [] }

    private func pixels(of element: XCUIElement) -> Picture {
        guard let image = upright(element.screenshot().image).cgImage else { return Picture() }
        var picture = Picture(width: image.width, height: image.height,
                              rgba: [UInt8](repeating: 0, count: image.width * image.height * 4))
        picture.rgba.withUnsafeMutableBytes { bytes in
            let context = CGContext(data: bytes.baseAddress, width: image.width, height: image.height, bitsPerComponent: 8,
                                    bytesPerRow: image.width * 4, space: CGColorSpaceCreateDeviceRGB(),
                                    bitmapInfo: CGImageAlphaInfo.noneSkipLast.rawValue)
            context?.draw(image, in: CGRect(x: 0, y: 0, width: image.width, height: image.height))
        }
        return picture
    }

    /// In landscape the pixels of a screenshot lie on their side, and only the image's orientation says so.
    private func upright(_ image: UIImage) -> UIImage {
        let format = UIGraphicsImageRendererFormat()
        format.scale = image.scale
        format.opaque = true
        format.preferredRange = .standard
        return UIGraphicsImageRenderer(size: image.size, format: format).image { _ in image.draw(at: .zero) }
    }

    private func color(_ picture: Picture, _ x: Int, _ y: Int) -> Int {
        let at = (y * picture.width + x) * 4
        return Int(picture.rgba[at] >> 3) << 10 | Int(picture.rgba[at + 1] >> 3) << 5 | Int(picture.rgba[at + 2] >> 3)
    }

    /// The generated editor has its title at the top left, and the knobs for Frequency and Level side by side in the
    /// middle, each with its name and value below.
    private func whatIsMissing(_ picture: Picture) -> String? {
        guard let panel = colors(picture).first else { return "editor-blank" }
        let knobs = knobs(in: picture)
        if knobs.isEmpty { return "editor-blank (no knob)" }
        if panel.share < 0.8 { return "editor-too-small (it covers \(panel.share) of its area)" }
        if knobs.count != 2 { return "editor-wrong (\(knobs.count) knobs)" }
        if !hasText(picture, panel.color, x: 0.01...0.3, y: 0.005...0.06) { return "editor-wrong (no title)" }
        for knob in knobs {
            let x = knob.map(\.dx), y = knob.map(\.dy)
            guard let left = x.min(), let right = x.max(), let top = y.min(), let bottom = y.max(),
                  abs(top - 0.5) < 0.2, left > 0.2, right < 0.8 else { return "editor-wrong (a knob is not in the middle)" }
            // From below the dial, which is 32 points beyond the last touch point, to below the value.
            let point = 2 / Double(picture.height)
            if !hasText(picture, panel.color, x: left...right, y: (bottom + 32 * point)...(bottom + 64 * point)) {
                return "editor-wrong (no text below a knob)"
            }
        }
        return nil
    }

    private func hasText(_ picture: Picture, _ panel: Int, x: ClosedRange<Double>, y: ClosedRange<Double>) -> Bool {
        var found = 0
        for row in Int(y.lowerBound * Double(picture.height))..<min(picture.height, Int(y.upperBound * Double(picture.height))) {
            for column in Int(x.lowerBound * Double(picture.width))..<Int(x.upperBound * Double(picture.width))
            where color(picture, column, row) != panel { found += 1 }
        }
        return found > 40
    }

    /// The colors away from the rounded edge, the most common first.
    private func colors(_ picture: Picture) -> [(color: Int, share: Double)] {
        var counts: [Int: Int] = [:]
        for y in stride(from: picture.height / 20, to: picture.height * 19 / 20, by: 2) {
            for x in stride(from: picture.width / 20, to: picture.width * 19 / 20, by: 2) {
                counts[color(picture, x, y), default: 0] += 1
            }
        }
        let total = Double(max(1, counts.values.reduce(0, +)))
        return counts.sorted { $0.value > $1.value }.map { ($0.key, Double($0.value) / total) }
    }

    /// Points on each knob, as shares of the area: the middles of patches of 8 by 8 points without the panel's color,
    /// grouped from left to right.
    private func knobs(in picture: Picture) -> [[CGVector]] {
        guard let panel = colors(picture).first?.color else { return [] }
        var points: [CGVector] = []
        for y in stride(from: 40, to: picture.height - 40, by: 24) {
            for x in stride(from: 40, to: picture.width - 40, by: 24)
            where [(-8, -8), (8, -8), (0, 0), (-8, 8), (8, 8)].allSatisfy({ color(picture, x + $0.0, y + $0.1) != panel }) {
                points.append(CGVector(dx: Double(x) / Double(picture.width), dy: Double(y) / Double(picture.height)))
            }
        }
        var groups: [[CGVector]] = []
        for point in points.sorted(by: { $0.dx < $1.dx }) {
            if let last = groups.last?.last, (point.dx - last.dx) * Double(picture.width) < 40 {
                groups[groups.count - 1].append(point)
            } else {
                groups.append([point])
            }
        }
        return groups
    }

    /// After a drag on one knob: that knob and its value look different, the other knob looks the same, and the editor
    /// kept its size, because an editor that moves under the finger is wrong too.
    private func whatDidNotRedraw(_ a: Picture, _ b: Picture, _ knobs: [[CGVector]], _ dragged: CGVector) -> String? {
        if a.width != b.width || a.height != b.height || a.rgba.isEmpty {
            return "editor-resized: \(a.width)x\(a.height) became \(b.width)x\(b.height) during the drag"
        }
        for knob in knobs {
            let share = changedShare(a, b, around: knob)
            if knob.contains(dragged) {
                if share < 0.02 { return "picture-unchanged: the parameter moved but its knob changed by \(share)" }
            } else if share > 0.001 {
                return "picture-wrong: a knob that was not touched changed by \(share)"
            }
        }
        return nil
    }

    /// The share of changed pixels in a knob with its name and value: 32 points around its touch points, 64 below them.
    private func changedShare(_ a: Picture, _ b: Picture, around knob: [CGVector]) -> Double {
        let x = knob.map { Int($0.dx * Double(a.width)) }, y = knob.map { Int($0.dy * Double(a.height)) }
        guard let left = x.min(), let right = x.max(), let top = y.min(), let bottom = y.max() else { return 0 }
        let rows = max(0, top - 64)..<min(a.height, bottom + 128), columns = max(0, left - 64)..<min(a.width, right + 64)
        var changed = 0
        for row in rows {
            for column in columns {
                let at = (row * a.width + column) * 4
                if (0..<3).contains(where: { abs(Int(a.rgba[at + $0]) - Int(b.rgba[at + $0])) > 16 }) { changed += 1 }
            }
        }
        return Double(changed) / Double(max(1, rows.count * columns.count))
    }

    /// The runner of a simulator can write to the Mac's folders.
    private func save(_ name: String) {
        let shot = XCUIScreen.main.screenshot()
        let attachment = XCTAttachment(screenshot: shot)
        attachment.name = name
        attachment.lifetime = .keepAlways
        add(attachment)
        if let folder = ProcessInfo.processInfo.environment["PROOF_DIR"] {
            try? shot.pngRepresentation.write(to: URL(fileURLWithPath: folder).appendingPathComponent("\(name).png"))
        }
    }
}
