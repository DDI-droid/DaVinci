// R11b Apple Network.framework QUIC sender: bulk stream plus events, echo read back from the server.
import Foundation
import Network
import Darwin

let recSize = 64
let tagEvent: UInt8 = 1
let tagBulk: UInt8 = 2

struct Config {
    var host = "127.0.0.1"
    var port: UInt16 = 4455
    var bulk: UInt64 = 256 << 20
    var cap = 30.0
    var warmup = 0.5
    var baseline = 3.0
    var hz = 200
    var samples = ""
    var prio = "none"
    var chunk = 256 * 1024
    var outstanding = 8 << 20
}

var cfg = Config()
let argv = CommandLine.arguments
var argIndex = 1
while argIndex + 1 < argv.count {
    let key = argv[argIndex]
    let value = argv[argIndex + 1]
    switch key {
    case "--host": cfg.host = value
    case "--port": cfg.port = UInt16(value) ?? cfg.port
    case "--bulk-bytes": cfg.bulk = UInt64(value) ?? cfg.bulk
    case "--cap-seconds": cfg.cap = Double(value) ?? cfg.cap
    case "--warmup": cfg.warmup = Double(value) ?? cfg.warmup
    case "--baseline": cfg.baseline = Double(value) ?? cfg.baseline
    case "--samples": cfg.samples = value
    case "--prio": cfg.prio = value
    case "--outstanding": cfg.outstanding = Int(value) ?? cfg.outstanding
    case "--chunk": cfg.chunk = Int(value) ?? cfg.chunk
    default: break
    }
    argIndex += 2
}

func nowNs() -> UInt64 { clock_gettime_nsec_np(CLOCK_MONOTONIC) }

func log(_ message: String) {
    FileHandle.standardError.write(Data(("nw " + message + "\n").utf8))
}

func cpuNs() -> UInt64 {
    var usage = rusage()
    getrusage(RUSAGE_SELF, &usage)
    let user = UInt64(usage.ru_utime.tv_sec) * 1_000_000_000 + UInt64(usage.ru_utime.tv_usec) * 1000
    let sys = UInt64(usage.ru_stime.tv_sec) * 1_000_000_000 + UInt64(usage.ru_stime.tv_usec) * 1000
    return user + sys
}

let q = DispatchQueue(label: "r11b.nw", qos: .userInteractive)
var finished = false
var connectionError = ""
var samples: [(UInt8, UInt32)] = []
var pBytes: UInt64 = 0
var pFirst: UInt64 = 0
var pNow: UInt64 = 0
var pCpu: UInt64 = 0
var pDone = false
var cpu0: UInt64 = 0
var state = 0
var seq: UInt64 = 0
var startNs: UInt64 = 0
var bulkStartNs: UInt64 = 0
var bulkSent: UInt64 = 0
var bulkOut = 0
var events: NWConnection?
var bulkConn: NWConnection?
var receiveCount = 0
var echoBuf = Data()
var echoTagSeen = false
var group: NWConnectionGroup?
var timer: DispatchSourceTimer?

let eventContext: NWConnection.ContentContext = cfg.prio == "relative"
    ? NWConnection.ContentContext(identifier: "events", expiration: 0, priority: 1.0, isFinal: false, antecedent: nil, metadata: nil)
    : NWConnection.ContentContext.defaultStream
let bulkContext: NWConnection.ContentContext = cfg.prio == "relative"
    ? NWConnection.ContentContext(identifier: "bulk", expiration: 0, priority: 0.0, isFinal: false, antecedent: nil, metadata: nil)
    : NWConnection.ContentContext.defaultStream
let chunkData = Data(repeating: 0x5a, count: cfg.chunk)

func quantile(_ values: [UInt32], _ q: Double) -> Double {
    if values.isEmpty { return -1 }
    let sorted = values.sorted()
    var index = Int((q * Double(sorted.count)).rounded(.up))
    index = max(1, min(sorted.count, index))
    return Double(sorted[index - 1])
}

func finish(_ completed: Bool) {
    if finished { return }
    finished = true
    let secs = (pFirst != 0 && pNow > pFirst) ? Double(pNow - pFirst) / 1e9 : 0.0
    let mbit = secs > 0 ? Double(pBytes) * 8.0 / secs / 1e6 : 0.0
    let senderCpu = cpu0 != 0 ? cpuNs() - cpu0 : 0
    var csv = ""
    var base = 0
    var load = 0
    for item in samples {
        csv += "\(item.0),\(item.1)\n"
        if item.0 == 0 { base += 1 } else { load += 1 }
    }
    if !cfg.samples.isEmpty {
        try? csv.write(toFile: cfg.samples, atomically: false, encoding: .utf8)
    }
    let err = connectionError.replacingOccurrences(of: "\"", with: "'")
    print("RESULT {\"lib\":\"apple-nw\",\"duty\":\"sender\",\"completed\":\(completed),\"bulk_bytes\":\(pBytes),\"bulk_s\":\(secs),\"goodput_mbit_s\":\(mbit),\"sender_cpu_ns\":\(senderCpu),\"receiver_cpu_ns\":\(pCpu),\"events_baseline\":\(base),\"events_loaded\":\(load),\"connection_error\":\"\(err)\"}")
    fflush(stdout)
    exit(0)
}

func fail(_ message: String) {
    if connectionError.isEmpty { connectionError = message }
    finish(false)
}

func u64(_ data: Data, _ offset: Int) -> UInt64 {
    data.withUnsafeBytes { $0.loadUnaligned(fromByteOffset: offset, as: UInt64.self) }
}

func u32(_ data: Data, _ offset: Int) -> UInt32 {
    data.withUnsafeBytes { $0.loadUnaligned(fromByteOffset: offset, as: UInt32.self) }
}

func onEchoBytes(_ data: Data) {
    if pBytes == 0 && samples.isEmpty { log("first echo bytes \(data.count)") }
    var chunk = data
    if !echoTagSeen && !chunk.isEmpty {
        chunk = chunk.dropFirst()
        echoTagSeen = true
    }
    echoBuf.append(chunk)
    while echoBuf.count >= recSize {
        let rec = Data(echoBuf.prefix(recSize))
        echoBuf = Data(echoBuf.dropFirst(recSize))
        let tSend = u64(rec, 8)
        let phase = u32(rec, 16)
        let flags = u32(rec, 20)
        let now = nowNs()
        if phase < 2 && now > tSend { samples.append((UInt8(phase), UInt32((now - tSend) / 1000))) }
        let bytes = u64(rec, 24)
        if bytes >= pBytes {
            pBytes = bytes
            pFirst = u64(rec, 32)
            pNow = u64(rec, 40)
            pCpu = u64(rec, 48)
        }
        if flags & 1 != 0 { pDone = true }
    }
}

func receiveLoop(_ connection: NWConnection, echo: Bool) {
    connection.receive(minimumIncompleteLength: 1, maximumLength: 65536) { data, context, isComplete, error in
        receiveCount += 1
        if receiveCount <= 6 { log("receive echo=\(echo) bytes=\(data?.count ?? -1) complete=\(isComplete) final=\(context?.isFinal ?? false) error=\(String(describing: error))") }
        if let data = data, !data.isEmpty, echo { onEchoBytes(data) }
        if let error = error {
            if !finished && echo { fail("receive error: \(error)") }
            return
        }
        if !isComplete || !(data?.isEmpty ?? true) { receiveLoop(connection, echo: echo) }
    }
}

func sendData(_ connection: NWConnection, _ data: Data, _ context: NWConnection.ContentContext, complete: Bool = false, then: (() -> Void)? = nil) {
    connection.send(content: data, contentContext: context, isComplete: complete, completion: .contentProcessed({ error in
        if let error = error, !finished { fail("send error: \(error)") }
        then?()
    }))
}

func pump() {
    guard let bulkConn = bulkConn else { return }
    while bulkSent < cfg.bulk && bulkOut < cfg.outstanding {
        let left = cfg.bulk - bulkSent
        let n = Int(min(UInt64(chunkData.count), left))
        let last = UInt64(n) == left
        let data = n == chunkData.count ? chunkData : chunkData.prefix(n)
        bulkSent += UInt64(n)
        bulkOut += n
        sendData(bulkConn, data, last ? NWConnection.ContentContext.finalMessage : bulkContext, complete: last) {
            q.async {
                bulkOut -= n
                pump()
            }
        }
    }
}

func put(_ value: UInt64, into data: inout Data, at offset: Int) {
    var v = value
    withUnsafeBytes(of: &v) { raw in
        for i in 0..<8 { data[offset + i] = raw[i] }
    }
}

func tick() {
    if finished { return }
    let now = nowNs()
    let el = Double(now - startNs) / 1e9
    if state == 1 && el >= cfg.warmup { state = 2 }
    if state == 2 && el >= cfg.warmup + cfg.baseline {
        state = 3
        bulkStartNs = now
        cpu0 = cpuNs()
        if let owner = group, let connection = NWConnection(from: owner) {
            bulkConn = connection
            connection.stateUpdateHandler = { s in
                log("bulk stream state \(s)")
                if case .failed(let e) = s { fail("bulk stream failed: \(e)") }
            }
            connection.start(queue: q)
           sendData(connection, Data([tagBulk]), bulkContext)
            pump()
        } else {
            fail("could not open the bulk stream")
            return
        }
    }
    if state == 3 {
        if pDone { finish(true); return }
        if Double(now - bulkStartNs) / 1e9 > cfg.cap { finish(false); return }
    }
    var rec = Data(count: recSize)
    seq += 1
    put(seq, into: &rec, at: 0)
    put(nowNs(), into: &rec, at: 8)
    let phase: UInt32 = state == 1 ? 2 : (state == 2 ? 0 : 1)
    rec.withUnsafeMutableBytes { raw in
        raw.storeBytes(of: phase, toByteOffset: 16, as: UInt32.self)
    }
    if let events = events { sendData(events, rec, eventContext) }
}

func makeOptions() -> NWProtocolQUIC.Options {
    let options = NWProtocolQUIC.Options(alpn: ["r11b"])
    options.idleTimeout = 120_000
    sec_protocol_options_set_peer_authentication_required(options.securityProtocolOptions, false)
    sec_protocol_options_set_verify_block(options.securityProtocolOptions, { _, _, complete in complete(true) }, q)
    return options
}

let endpoint = NWEndpoint.hostPort(host: NWEndpoint.Host(cfg.host), port: NWEndpoint.Port(rawValue: cfg.port)!)
group = NWConnectionGroup(with: NWMultiplexGroup(to: endpoint), using: NWParameters(quic: makeOptions()))

group?.newConnectionHandler = { connection in
    connection.start(queue: q)
    receiveLoop(connection, echo: false)
}
group?.stateUpdateHandler = { newState in
    log("group state \(newState)")
    switch newState {
    case .ready:
        guard let owner = group, let connection = NWConnection(from: owner) else {
            fail("could not open the event stream")
            return
        }
        events = connection
        connection.stateUpdateHandler = { s in
            log("event stream state \(s)")
            if case .failed(let e) = s { fail("event stream failed: \(e)") }
        }
        connection.start(queue: q)
       sendData(connection, Data([tagEvent]), eventContext)
        receiveLoop(connection, echo: true)
        startNs = nowNs()
        state = 1
        let source = DispatchSource.makeTimerSource(queue: q)
        source.schedule(deadline: .now(), repeating: .nanoseconds(1_000_000_000 / cfg.hz), leeway: .nanoseconds(50_000))
        source.setEventHandler { tick() }
        source.resume()
        timer = source
    case .failed(let error):
        fail("connection group failed: \(error)")
    case .cancelled:
        if !finished { fail("connection group cancelled") }
    default:
        break
    }
}
group?.start(queue: q)
q.asyncAfter(deadline: .now() + 20) {
    if state == 0 { fail("handshake did not finish in 20 seconds") }
}
dispatchMain()
