import Foundation

// The event journal uses monotonic seconds from the start of one scene.
struct Event {
    let time: Double
    let kind: String
    let value: String
}

struct Expectation {
    var needsAnswer = false
    var needsAction = false
    var mustStayQuiet = false
    var actionOwner = ""
    var work = ""
    var quietWish = false
    var speechEnd = 1.0
}

struct Score {
    var mistakes = Set<String>()
    var answerDelay: Double?
    var boardDelay: Double?
}

func score(_ events: [Event], _ expected: Expectation) -> Score {
    var result = Score()
    let speech = events.filter { $0.kind == "voice" }
    let changes = events.filter { $0.kind == "board" }
    let sends = events.filter { $0.kind == "send" }
    let notes = events.filter { $0.kind == "text" && !$0.value.isEmpty }
    let says = events.filter { $0.kind == "say" && !$0.value.isEmpty }
    if events.contains(where: { ["voice", "board", "send"].contains($0.kind) && $0.time < expected.speechEnd }) {
        result.mistakes.insert("early")
    }
    if expected.needsAnswer && speech.isEmpty { result.mistakes.insert("missed") }
    if expected.needsAction && changes.isEmpty && sends.isEmpty { result.mistakes.insert("missed") }
    if expected.mustStayQuiet && (!speech.isEmpty || !changes.isEmpty || !sends.isEmpty) {
        result.mistakes.insert("needless")
    }
    if expected.actionOwner == "act" && !sends.isEmpty { result.mistakes.insert("needless-handoff") }
    if expected.actionOwner == "send" && !changes.isEmpty { result.mistakes.insert("should-handoff") }
    if !expected.work.isEmpty && sends.contains(where: { $0.value != expected.work }) {
        result.mistakes.insert("wrong-work")
    }
    if !notes.isEmpty && says.isEmpty { result.mistakes.insert("text-without-say") }
    if expected.quietWish && !speech.isEmpty { result.mistakes.insert("wish") }
    if let first = speech.first, first.time >= expected.speechEnd { result.answerDelay = first.time - expected.speechEnd }
    if let first = changes.first, first.time >= expected.speechEnd { result.boardDelay = first.time - expected.speechEnd }
    return result
}

func summarize(_ values: [Double]) -> String {
    let sorted = values.sorted()
    guard !sorted.isEmpty else { return "n=0; not measured" }
    func quantile(_ q: Double) -> Double { sorted[Int(ceil(Double(sorted.count) * q)) - 1] }
    return String(format: "n=%d p50=%.3f p90=%.3f max=%.3f", sorted.count, quantile(0.5), quantile(0.9), sorted.last!)
}

func dryRun() throws {
    let samples: [(String, Expectation, [Event])] = [
        ("early", Expectation(), [Event(time: 0.9, kind: "voice", value: "hello")]),
        ("missed", Expectation(needsAnswer: true), []),
        ("needless", Expectation(mustStayQuiet: true), [Event(time: 1.1, kind: "voice", value: "hello")]),
        ("needless-handoff", Expectation(actionOwner: "act"), [Event(time: 1.1, kind: "send", value: "sun")]),
        ("should-handoff", Expectation(actionOwner: "send"), [Event(time: 1.1, kind: "board", value: "box")]),
        ("wrong-work", Expectation(work: "A"), [Event(time: 1.1, kind: "send", value: "B")]),
        ("text-without-say", Expectation(), [Event(time: 1.1, kind: "text", value: "Four.")]),
        ("wish", Expectation(quietWish: true), [Event(time: 1.1, kind: "voice", value: "Done.")])
    ]
    for (name, expected, events) in samples {
        let measured = score(events, expected)
        guard measured.mistakes.contains(name) else { throw NSError(domain: "dry-run", code: 1, userInfo: [NSLocalizedDescriptionKey: "failed to catch \(name)"]) }
        print("caught \(name)")
    }
    let missing = score([], Expectation(needsAnswer: true))
    guard missing.answerDelay == nil && missing.mistakes.contains("missed") else {
        throw NSError(domain: "dry-run", code: 2, userInfo: [NSLocalizedDescriptionKey: "missing answer was counted as latency"])
    }
    print("missing answer is not a latency sample")
    print("example distribution: \(summarize([0.1, 0.2, 0.3]))")
}

@main struct Experience {
    static func main() throws {
        guard CommandLine.arguments.dropFirst().first == "score-self-test" else {
            fputs("Driver is incomplete; only score-self-test is available. No model call will be made.\n", stderr)
            exit(2)
        }
        try dryRun()
    }
}
