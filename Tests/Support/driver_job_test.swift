import Foundation

// Runs a fake driver through real launchd under a throwaway label. Never touches the dock.
@main
struct DriverJobTest {
    static func wait(_ what: String, seconds: Double = 12, until done: () -> Bool) {
        let deadline = Date().addingTimeInterval(seconds)
        while !done(), Date() < deadline { RunLoop.main.run(until: Date().addingTimeInterval(0.02)) }
        guard done() else { print("FAIL timed out waiting until \(what)"); exit(1) }
    }

    static func main() throws {
        let mode = CommandLine.arguments[1], label = CommandLine.arguments[2]
        let directory = URL(fileURLWithPath: CommandLine.arguments[3])
        let driver = directory.appendingPathComponent("driver")
        let log = directory.appendingPathComponent("logs/service.log")
        func text() -> String { (try? String(contentsOf: log, encoding: .utf8)) ?? "" }
        for round in 1...(mode == "stop" ? 2 : 1) {
            let job = DriverJob(label: label)
            var exits = 0
            job.onExit = { exits += 1 }
            if mode == "child" { try job.startAsChild(driver, ["serve"], directory: directory) }
            else { job.start(driver, ["serve"], directory: directory, log: log) }
            switch mode {
            case "refused": break
            case "early-stop": job.terminate()
            case "crash-owner":
                wait("the driver is up") { text().contains("up ") }
                print("pid \(job.processIdentifier)"); fflush(stdout)
                kill(getpid(), SIGKILL)
            default:
                wait("the driver is up") { job.processIdentifier > 1 && (mode == "child" || text().components(separatedBy: "up ").count == round + 1) }
                job.terminate()
            }
            wait("the exit is reported") { exits > 0 }
            RunLoop.main.run(until: Date().addingTimeInterval(0.2))
            guard exits == 1, !job.isRunning, job.processIdentifier == 0 else { print("FAIL exit state"); exit(1) }
        }
        print("PASS")
    }
}
