import XCTest

// Driven one test at a time by ios/ci/ipad_launch_check.sh, which starts the
// game itself with simctl (XCUIApplication.launch waits for an app to go
// idle, and a game never does). The tests only talk to the home screen
// process, which owns every app window's frame, its resize handle and its
// window controls. Settings reach a test as TEST_RUNNER_<NAME> in
// xcodebuild's environment.
final class WindowTests: XCTestCase {
    let springboard = XCUIApplication(bundleIdentifier: "com.apple.springboard")

    func env(_ name: String, _ fallback: String) -> String {
        ProcessInfo.processInfo.environment[name] ?? fallback
    }
    var outDir: String { env("SHOT_DIR", NSTemporaryDirectory()) }
    var tag: String { env("SHOT_TAG", "x") }
    var appID: String { env("APP_ID", "cc.gfm.Newtonia") }

    override func setUp() {
        continueAfterFailure = true
    }

    func write(_ name: String, _ text: String) {
        let path = (outDir as NSString).appendingPathComponent(name)
        do { try text.write(toFile: path, atomically: true, encoding: .utf8) }
        catch { NSLog("WindowTests: could not write %@: %@", path, "\(error)") }
    }

    func shot(_ name: String) {
        let path = (outDir as NSString).appendingPathComponent(name)
        let png = XCUIScreen.main.screenshot().pngRepresentation
        do { try png.write(to: URL(fileURLWithPath: path)) }
        catch { NSLog("WindowTests: could not write %@: %@", path, "\(error)") }
    }

    func any(_ format: String, _ arg: String) -> XCUIElement {
        springboard.descendants(matching: .any)
            .matching(NSPredicate(format: format, arg)).firstMatch
    }

    // "<tag>-frames.txt": the screen and the app's window, in points, as
    // the home screen has them: "screen W H scale S window X Y W H".
    func writeFrames() {
        let card = any("identifier BEGINSWITH %@", "card:" + appID + ":")
        guard card.waitForExistence(timeout: 20) else {
            write("\(tag)-springboard.txt", springboard.debugDescription)
            XCTFail("the home screen shows no window for \(appID)")
            return
        }
        let s = springboard.frame
        let c = card.frame
        let scale = XCUIScreen.main.screenshot().image.scale
        write("\(tag)-frames.txt", String(
            format: "screen %.0f %.0f scale %.0f window %.0f %.0f %.0f %.0f\n",
            s.width, s.height, scale, c.minX, c.minY, c.width, c.height))
    }

    func testFrames() {
        writeFrames()
    }

    // Settings (started by the script) > Multitasking & Gestures >
    // Windowed Apps.
    func testWindowedApps() {
        let settings = XCUIApplication(bundleIdentifier: "com.apple.Preferences")
        func find(_ formats: [String], _ arg: String) -> XCUIElement? {
            for f in formats {
                let e = settings.descendants(matching: .any)
                    .matching(NSPredicate(format: f, arg)).firstMatch
                if e.exists { return e }
            }
            return nil
        }
        _ = settings.wait(for: .runningForeground, timeout: 30)
        var found: XCUIElement?
        for _ in 0..<8 {
            found = find(["label BEGINSWITH[c] %@"], "Multitasking")
            if found != nil { break }
            // The sidebar is a lazy list: scroll it.
            let a = settings.coordinate(withNormalizedOffset: CGVector(dx: 0.15, dy: 0.7))
            let b = settings.coordinate(withNormalizedOffset: CGVector(dx: 0.15, dy: 0.35))
            a.press(forDuration: 0.05, thenDragTo: b)
            sleep(1)
        }
        guard let row = found else {
            write("\(tag)-settings.txt", settings.debugDescription)
            XCTFail("Settings has no Multitasking row")
            return
        }
        row.tap()
        sleep(3)
        write("\(tag)-settings-before.txt", settings.debugDescription)
        guard let mode = find(["elementType == 9 AND label BEGINSWITH[c] %@",
                               "elementType == 75 AND label BEGINSWITH[c] %@",
                               "label ==[c] %@", "label BEGINSWITH[c] %@",
                               "label CONTAINS[c] %@"], "Windowed Apps") else {
            XCTFail("Settings offers no Windowed Apps mode")
            return
        }
        mode.tap()
        sleep(3)
        write("\(tag)-settings.txt", settings.debugDescription)
    }

    func card() -> XCUIElement {
        any("identifier BEGINSWITH %@", "card:" + appID + ":")
    }

    // A point of the screen, in points from its top left corner.
    func point(_ x: CGFloat, _ y: CGFloat) -> XCUICoordinate {
        springboard.coordinate(withNormalizedOffset: .zero).withOffset(CGVector(dx: x, dy: y))
    }

    func drag(_ a: XCUICoordinate, _ dx: Double, _ dy: Double) {
        let b = a.withOffset(CGVector(dx: dx, dy: dy))
        a.press(forDuration: 0.6, thenDragTo: b, withVelocity: .slow, thenHoldForDuration: 0.6)
        sleep(2)
    }

    // Resize the window by (dx, dy) points from its bottom right corner.
    // A window has a handle there ("resize-grabber"), except that an app
    // which hides the home indicator has it hidden too: then drag the
    // corner itself, where a first touch may only wake the handle.
    // Returns how it was done, "" if the window kept its size.
    func resize(_ dx: Double, _ dy: Double) -> String {
        let window = card()
        guard window.waitForExistence(timeout: 20) else { return "" }
        let before = window.frame
        let grabber = any("identifier == %@", "resize-grabber")
        let found = grabber.waitForExistence(timeout: 8)
        write("\(tag)-springboard.txt", springboard.debugDescription)
        if found {
            // The handle hangs over the window's corner, which can be the
            // screen's: press inside the window.
            drag(grabber.coordinate(withNormalizedOffset: CGVector(dx: 0.3, dy: 0.3)), dx, dy)
            if window.frame != before { return "handle" }
        }
        for attempt in 1...3 {
            let inset = CGFloat(2 + 4 * attempt)
            drag(point(before.maxX - inset, before.maxY - inset), dx, dy)
            if window.frame != before { return "corner, try \(attempt)" }
            if grabber.exists {
                drag(grabber.coordinate(withNormalizedOffset: CGVector(dx: 0.3, dy: 0.3)), dx, dy)
                if window.frame != before { return "handle after a touch in the corner" }
            }
        }
        write("\(tag)-springboard-after.txt", springboard.debugDescription)
        return ""
    }

    // Drag the window's bottom right corner by DRAG = "dx,dy" points.
    func testResize() {
        let v = env("DRAG", "-250,-400").split(separator: ",").compactMap { Double($0) }
        XCTAssertEqual(v.count, 2)
        let how = resize(v[0], v[1])
        write("\(tag)-how.txt", how + "\n")
        XCTAssertNotEqual(how, "", "the window did not follow a drag of its corner")
        writeFrames()
    }

    // The window controls open into close, minimise and zoom buttons on a
    // first tap; zoom makes the window full screen. An app that hides the
    // status bar shows them after a swipe down from its top edge. Failing
    // that, drag the corner out to the screen's.
    func testFullScreen() {
        let window = card()
        _ = window.waitForExistence(timeout: 20)
        let controls = any("identifier == %@", "window-controls:" + appID)
        var how = ""
        if !controls.waitForExistence(timeout: 8) {
            let f = window.frame
            let a = point(f.midX, f.minY + 2)
            a.press(forDuration: 0.1, thenDragTo: a.withOffset(CGVector(dx: 0, dy: 120)))
            sleep(2)
        }
        write("\(tag)-springboard.txt", springboard.debugDescription)
        if controls.exists {
            controls.tap()
            let zoom = any("identifier == %@", "Zoom-button")
            if zoom.waitForExistence(timeout: 10) {
                zoom.tap()
                sleep(3)
                how = "zoom button"
            } else {
                write("\(tag)-springboard-controls.txt", springboard.debugDescription)
            }
        }
        if window.frame != springboard.frame {
            let by = resize(Double(springboard.frame.width), Double(springboard.frame.height))
            if by != "" { how = by }
        }
        write("\(tag)-how.txt", how + "\n")
        XCTAssertNotEqual(how, "", "found no way to make the window full screen")
        writeFrames()
    }

    // The home screen's elements with APP_ID in front, for reference.
    func testDump() {
        write("\(tag)-springboard.txt", springboard.debugDescription)
        writeFrames()
    }
}
