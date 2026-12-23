import AppKit
import SwiftUI

final class SliderState: ObservableObject {
    @Published var value = 0.5
    var commits: [Double] = []
}

struct SliderHarness: View {
    @ObservedObject var state: SliderState
    var body: some View {
        HalftoneSlider(value: $state.value, onCommit: { state.commits.append($0) },
                       label: "Left picture brightness",
                       announcedValue: "\(Int(10 + state.value * 90)) percent")
            .frame(width: 200, height: 24)
    }
}

@main
struct SliderTest {
    static func findSlider(_ item: Any, depth: Int = 0) -> AnyObject? {
        guard depth < 20 else { return nil }
        // SwiftUI's virtual nodes implement the selectors without declaring conformance.
        let element = item as AnyObject
        if element.accessibilityRole?() == .slider { return element }
        for child in element.accessibilityChildren?() ?? [] {
            if let found = findSlider(child, depth: depth + 1) { return found }
        }
        return nil
    }

    static var failed = false

    /// Report every failure in one run. The CI runner's macOS is not the one on a developer's Mac.
    static func check(_ passed: Bool, _ message: String) {
        guard !passed else { return }
        failed = true
        print("FAIL " + message)
    }

    @MainActor
    static func main() {
        NSApplication.shared.setActivationPolicy(.prohibited)
        NSApplication.shared.accessibilitySetValue(true,
            forAttribute: NSAccessibility.Attribute(rawValue: "AXEnhancedUserInterface"))
        let state = SliderState()
        let hosting = NSHostingView(rootView: SliderHarness(state: state))
        let window = NSWindow(contentRect: NSRect(x: 0, y: 0, width: 200, height: 24),
                              styleMask: [.titled], backing: .buffered, defer: false)
        window.contentView = hosting
        window.setFrameOrigin(NSPoint(x: 40000, y: 40000))
        window.orderFront(nil)
        defer { window.orderOut(nil) }
        window.layoutIfNeeded()
        window.displayIfNeeded()
        RunLoop.current.run(until: Date().addingTimeInterval(0.1))
        guard let slider = findSlider(hosting) else { fatalError("No accessible native slider") }
        check(slider.accessibilityLabel?() == "Left picture brightness", "label")
        check(slider.accessibilityValueDescription?() == "55 percent", "initial value description")
        // Judge these actions by what they do. What they return differs between macOS versions.
        let increments = (0..<5).map { _ in slider.accessibilityPerformIncrement?() }
        RunLoop.current.run(until: Date().addingTimeInterval(0.25))
        check(state.value > 0.5 && state.commits == [state.value],
              "increments must coalesce to one final commit: value \(state.value), "
              + "commits \(state.commits), returned \(increments), element \(type(of: slider))")
        let announced = "\(Int(10 + state.value * 90)) percent"
        check(slider.accessibilityValueDescription?() == announced, "value description after increments")
        let beforeDecrement = state.value
        state.commits = []
        let decrement = slider.accessibilityPerformDecrement?()
        RunLoop.current.run(until: Date().addingTimeInterval(0.25))
        check(state.value < beforeDecrement && state.commits == [state.value],
              "decrement: value \(beforeDecrement) to \(state.value), commits \(state.commits), "
              + "returned \(String(describing: decrement))")
        let beforeKey = state.value
        state.commits = []
        window.makeKey()
        window.makeFirstResponder(hosting)
        slider.setAccessibilityFocused?(true)
        let arrow = "\u{F703}"
        let event = NSEvent.keyEvent(with: .keyDown, location: .zero, modifierFlags: [],
                                    timestamp: ProcessInfo.processInfo.systemUptime,
                                    windowNumber: window.windowNumber, context: nil,
                                    characters: arrow, charactersIgnoringModifiers: arrow,
                                    isARepeat: false, keyCode: 124)!
        window.sendEvent(event)
        RunLoop.current.run(until: Date().addingTimeInterval(0.25))
        check(state.value > beforeKey && state.commits == [state.value],
              "arrow key must commit the focused slider value: \(beforeKey) to \(state.value), "
              + "commits \(state.commits), key window \(window.isKeyWindow)")
        if failed { exit(1) }
        print("PASS slider accessibility")
    }
}
