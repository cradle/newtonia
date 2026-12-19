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

    // Drag the window's resize handle by DRAG = "dx,dy" points.
    func testResize() {
        let v = env("DRAG", "150,-400").split(separator: ",").compactMap { Double($0) }
        XCTAssertEqual(v.count, 2)
        let grabber = any("identifier == %@", "resize-grabber")
        let found = grabber.waitForExistence(timeout: 20)
        write("\(tag)-springboard.txt", springboard.debugDescription)
        guard found else {
            XCTFail("the window has no resize handle")
            return
        }
        // The handle hangs over the window's corner, which can be the
        // screen's: press inside the window.
        let a = grabber.coordinate(withNormalizedOffset: CGVector(dx: 0.3, dy: 0.3))
        let b = a.withOffset(CGVector(dx: v[0], dy: v[1]))
        a.press(forDuration: 0.6, thenDragTo: b, withVelocity: .slow, thenHoldForDuration: 0.6)
        sleep(2)
        writeFrames()
    }

    // The window controls open into close, minimise and zoom buttons on a
    // first tap; zoom makes the window full screen.
    func testFullScreen() {
        let controls = any("identifier == %@", "window-controls:" + appID)
        guard controls.waitForExistence(timeout: 20) else {
            write("\(tag)-springboard.txt", springboard.debugDescription)
            XCTFail("the window has no window controls")
            return
        }
        controls.tap()
        let zoom = any("identifier == %@", "Zoom-button")
        if zoom.waitForExistence(timeout: 10) {
            zoom.tap()
        } else {
            write("\(tag)-springboard.txt", springboard.debugDescription)
            XCTFail("the window controls offer no zoom button")
        }
        sleep(3)
        writeFrames()
    }
}
