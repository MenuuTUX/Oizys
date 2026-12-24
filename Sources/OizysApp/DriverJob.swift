import Darwin
import Foundation

/// The production driver, run as its own launchd job.
///
/// macOS keeps a Screen Recording item in the menu bar for a capture made by a process the app
/// started. The same driver started by launchd leaves only the purple privacy dot. launchd also
/// means the driver can outlive a crashed app, so the driver is told who owns it and stops
/// when that process is gone.
///
/// Main thread only. launchctl runs on a private queue because it can wait for an old job.
final class DriverJob {
    static let label = "org.oizys.Oizys.driver"

    private(set) var isRunning = false
    private(set) var processIdentifier: pid_t = 0
    /// Called once on the main thread, after the job is unloaded and its label is free again.
    var onExit: (() -> Void)?

    private let target: String
    private let label: String
    private let queue = DispatchQueue(label: "org.oizys.driver-job")
    private var child: Process?
    private var watcher: DispatchSourceProcess?   // queue only
    private var pid: pid_t = 0                    // queue only

    init(label: String = DriverJob.label) {
        self.label = label
        target = "gui/\(getuid())/\(label)"
    }

    /// Start through launchd. `directory` holds the job description and is the working directory.
    func start(_ executable: URL, _ arguments: [String], directory: URL, log: URL) {
        isRunning = true
        let job: [String: Any] = [
            "Label": label,
            "ProgramArguments": [executable.path] + arguments + ["--owner-pid=\(getpid())"],
            "WorkingDirectory": directory.path,
            "RunAtLoad": true, "ProcessType": "Interactive", "ExitTimeOut": 12,
            "StandardOutPath": log.path, "StandardErrorPath": log.path,
        ]
        queue.async { [self] in
            let plist = directory.appendingPathComponent(label + ".plist")
            do {
                try FileManager.default.createDirectory(at: log.deletingLastPathComponent(),
                                                        withIntermediateDirectories: true)
                try PropertyListSerialization.data(fromPropertyList: job, format: .xml, options: 0)
                    .write(to: plist, options: .atomic)
            } catch { finish(); return }
            // A job left by a crashed app may still be releasing the dock; wait for its label.
            launchctl("bootout", target)
            let deadline = Date().addingTimeInterval(15)
            while launchctl("bootstrap", "gui/\(getuid())", plist.path).status != 0 {
                guard Date() < deadline else { finish(); return }
                Thread.sleep(forTimeInterval: 0.25)
            }
            guard let started = jobPID() else { finish(); return }
            pid = started
            DispatchQueue.main.async { if self.isRunning { self.processIdentifier = started } }
            let source = DispatchSource.makeProcessSource(identifier: started, eventMask: .exit, queue: queue)
            source.setEventHandler { [self] in finish() }
            watcher = source
            source.resume()
        }
    }

    /// Start as a child of the app, which is how a driver that launchd cannot run still works.
    func startAsChild(_ executable: URL, _ arguments: [String], directory: URL) throws {
        let process = Process()
        process.executableURL = executable
        process.arguments = arguments
        process.currentDirectoryURL = directory
        process.standardInput = FileHandle.nullDevice
        // LaunchAgent routes this app's stderr to service.log. Keep the worker's diagnostics
        // there too; /dev/null made a failed handoff indistinguishable from a slow startup.
        process.standardOutput = FileHandle.standardError
        process.standardError = FileHandle.standardError
        process.terminationHandler = { [weak self] _ in DispatchQueue.main.async { self?.exited() } }
        try process.run()
        child = process
        processIdentifier = process.processIdentifier
        isRunning = true
    }

    /// Ask the driver to release the dock. Returns at once; `onExit` follows.
    func terminate() {
        if let child { child.terminate(); return }
        // Queued behind start, so a stop during startup reaches the job it was meant for.
        queue.async { [self] in askToStop() }
    }

    /// launchd reports a process before it has become the driver, and a signal that lands in
    /// that gap is lost. Asking twice does the driver no harm, so ask until it has gone.
    private func askToStop() {
        guard pid > 1 else { return }
        kill(pid, SIGTERM)
        queue.asyncAfter(deadline: .now() + 0.5) { [self] in askToStop() }
    }

    private func finish() {
        guard pid >= 0 else { return }
        pid = -1
        watcher?.cancel(); watcher = nil
        launchctl("bootout", target)
        DispatchQueue.main.async { self.exited() }
    }

    private func exited() {
        guard isRunning else { return }
        isRunning = false; processIdentifier = 0
        onExit?()
    }

    private func jobPID() -> pid_t? {
        for _ in 0..<40 {
            let output = launchctl("print", target).output
            for line in output.split(separator: "\n") {
                let words = line.split(separator: " ")
                if words.count == 3, words[0].trimmingCharacters(in: .whitespaces) == "pid", words[1] == "=" {
                    return pid_t(words[2])
                }
            }
            // It has run and gone, so there is nothing left to wait for.
            if output.contains("runs = 1") { return nil }
            Thread.sleep(forTimeInterval: 0.05)
        }
        return nil
    }

    @discardableResult
    private func launchctl(_ arguments: String...) -> (status: Int32, output: String) {
        let process = Process(), pipe = Pipe()
        process.executableURL = URL(fileURLWithPath: "/bin/launchctl")
        process.arguments = arguments
        process.standardOutput = pipe
        process.standardError = FileHandle.nullDevice
        do { try process.run() } catch { return (1, "") }
        let data = pipe.fileHandleForReading.readDataToEndOfFile()
        process.waitUntilExit()
        return (process.terminationStatus, String(decoding: data, as: UTF8.self))
    }
}
