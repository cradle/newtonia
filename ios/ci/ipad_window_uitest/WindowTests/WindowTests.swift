import XCTest

// Driven one test at a time by ios/ci/ipad_launch_check.sh, which starts the
// game itself with simctl (XCUIApplication.launch waits for an app to go
// idle, and a game never does). The tests only talk to the home screen
// process, which owns every app window's frame, its resize handle and its
// window controls ("card:<bundle id>:...", "resize-grabber",
// "window-controls:<bundle id>" and its "Zoom-button"). Settings reach a test as TEST_RUNNER_<NAME> in
// xcodebuild's environment.
final class WindowTests: XCTestCase {
    let springboard = XCUIApplication(bundleIdentifier: "com.apple.springboard")

    func env(_ name: String, _ fallback: String) -> String {
        ProcessInfo.processInfo.environment[name] ?? fallback
    }
    var outDir: String { env("SHOT_DIR", NSTemporaryDirectory()) }
    var tag: String { env("SHOT_TAG", "x") }
    var appID: String { env("APP_ID", "cc.gfm.Newtonia") }
    // The script's second try of a test whose first ran out of time. That
    // first try may have moved the window before it was stopped (it had
    // zoomed the window 18 s before its 240 s ran out, 2026-12-19), so a
    // second try that finds the window already where the test puts it
    // says so and passes: the stage before checked where it started, and
    // the script checks where it is now.
    var secondTry: Bool { env("SECOND_TRY", "0") == "1" }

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
    // A window has a handle there ("resize-grabber"); the home screen
    // does not always list it for a full screen window, so failing that
    // drag the corner itself. Returns how it was done, "" if the window
    // kept its size.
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
        let window = card()
        let how: String
        if secondTry && window.waitForExistence(timeout: 20) && window.frame != springboard.frame {
            how = "in a window already, by the first try"
        } else {
            how = resize(v[0], v[1])
        }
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
        if secondTry && window.frame == springboard.frame {
            write("\(tag)-how.txt", "full screen already, by the first try\n")
            writeFrames()
            return
        }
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
}
