import AppKit
import Foundation

enum SidecarBridge {
    static var availabilityChecks = 0
    static var supported = false
    static var available: Bool {
        availabilityChecks += 1
        return supported
    }
    static var deviceLookups = 0

    static func isConnected() -> Bool { false }
    static func device(named: String) -> (name: String, handle: NSObject)? {
        deviceLookups += 1
        return nil
    }
    static func connect(_ device: NSObject, done: @escaping (Error?) -> Void = { _ in }) -> Bool { false }
}

@main
struct SidecarAutoTest {
    static func main() {
        let auto = SidecarAuto.shared
        var enabled = false
        auto.start { SidecarAuto.Settings(enabled: enabled, requireDesk: false, device: "") }
        precondition(auto.status == "Off" && SidecarBridge.availabilityChecks == 0)
        enabled = true
        auto.settingsChanged()
        precondition(auto.status == "Unavailable on this version of macOS")

        SidecarBridge.supported = true
        NotificationCenter.default.post(name: Notification.Name("SidecarDevicesChangedNotification"), object: nil)
        precondition(auto.status == "Waiting for an iPad")
        precondition(SidecarBridge.deviceLookups == 1)

        auto.start { SidecarAuto.Settings(enabled: true, requireDesk: false, device: "") }
        precondition(SidecarBridge.deviceLookups == 2)
        NotificationCenter.default.post(name: Notification.Name("SidecarDevicesChangedNotification"), object: nil)
        precondition(SidecarBridge.deviceLookups == 3)
        auto.start { SidecarAuto.Settings() }
        NotificationCenter.default.post(name: Notification.Name("SidecarDevicesChangedNotification"), object: nil)
        precondition(auto.status == "Off" && SidecarBridge.deviceLookups == 3)
        print("PASS sidecar auto")
    }
}
