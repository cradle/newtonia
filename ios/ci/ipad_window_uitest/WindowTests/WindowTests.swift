import XCTest

// Driven one test at a time by ios/ci/ipad_launch_check.sh, which starts the
// game itself with simctl (XCUIApplication.launch waits for an app to go
// idle, and a game never does). Settings reach a test as TEST_RUNNER_<NAME>
// in xcodebuild's environment.
final class WindowTests: XCTestCase {
    let springboard = XCUIApplication(bundleIdentifier: "com.apple.springboard")

    func env(_ name: String, _ fallback: String) -> String {
        ProcessInfo.processInfo.environment[name] ?? fallback
    }
    var outDir: String { env("SHOT_DIR", NSTemporaryDirectory()) }
    var tag: String { env("SHOT_TAG", "x") }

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

    // What the home screen process has on screen, as text.
    func testDumpSpringboard() {
        write("\(tag)-springboard.txt", springboard.debugDescription)
    }

    // One finger drag across the screen: DRAG = "x0,y0,x1,y1", each a
    // fraction of the screen.
    func testDrag() {
        let v = env("DRAG", "0.99,0.99,0.6,0.6").split(separator: ",").compactMap { Double($0) }
        XCTAssertEqual(v.count, 4)
        let a = springboard.coordinate(withNormalizedOffset: CGVector(dx: v[0], dy: v[1]))
        let b = springboard.coordinate(withNormalizedOffset: CGVector(dx: v[2], dy: v[3]))
        a.press(forDuration: 0.5, thenDragTo: b, withVelocity: .slow, thenHoldForDuration: 0.5)
    }

    func testSettings() {
        let settings = XCUIApplication(bundleIdentifier: "com.apple.Preferences")
        settings.launch()
        sleep(3)
        shot("\(tag)-settings.png")
        write("\(tag)-settings.txt", settings.debugDescription)
        let item = settings.descendants(matching: .any)
            .matching(NSPredicate(format: "label CONTAINS[c] 'Multitasking'")).firstMatch
        if item.waitForExistence(timeout: 10) {
            item.tap()
            sleep(3)
            shot("\(tag)-settings-multitasking.png")
            write("\(tag)-settings-multitasking.txt", settings.debugDescription)
        } else {
            write("\(tag)-settings-multitasking.txt", "no element with Multitasking in its label")
        }
        settings.terminate()
    }
}
