import Foundation
import AVFoundation

func now() -> Double { ProcessInfo.processInfo.systemUptime }
func report(_ object: [String: Any]) {
    if let data = try? JSONSerialization.data(withJSONObject: object, options: [.sortedKeys]),
       let line = String(data: data, encoding: .utf8) { print(line); fflush(stdout) }
}

final class Samples: @unchecked Sendable {
    let lock = NSLock()
    var rows: [(Double, Double)] = []
    func add(_ time: Double, _ level: Double) { lock.lock(); rows.append((time, level)); lock.unlock() }
    func after(_ time: Double) -> [(Double, Double)] { lock.lock(); defer { lock.unlock() }; return rows.filter { $0.0 >= time } }
}

@main struct PlaybackProbe {
    static func main() async {
        let audioURL = URL(fileURLWithPath: NSTemporaryDirectory()).appendingPathComponent("voice-mix-probe.caf")
        do {
            let file = try AVAudioFile(forReading: audioURL)
            let format = file.processingFormat
            guard let source = AVAudioPCMBuffer(pcmFormat: format, frameCapacity: AVAudioFrameCount(file.length)) else { return }
            try file.read(into: source)
            guard let channels = source.floatChannelData else { throw NSError(domain: "nonfloat audio", code: 1) }
            var best = 0
            var energy: Float = 0
            for start in stride(from: 0, to: Int(source.frameLength) - 512, by: 512) {
                var value: Float = 0
                for i in 0..<512 { value += channels[0][start + i] * channels[0][start + i] }
                if value > energy { energy = value; best = start }
            }
            guard energy > 0, let segment = AVAudioPCMBuffer(pcmFormat: format, frameCapacity: 512), let dst = segment.floatChannelData else {
                throw NSError(domain: "no voice segment", code: 2)
            }
            segment.frameLength = 512
            for c in 0..<Int(format.channelCount) { for i in 0..<512 { dst[c][i] = channels[c][best + i] } }
            let engine = AVAudioEngine()
            let player = AVAudioPlayerNode()
            engine.attach(player)
            engine.connect(player, to: engine.mainMixerNode, format: format)
            let outputFormat = engine.mainMixerNode.outputFormat(forBus: 0)
            let samples = Samples()
            engine.mainMixerNode.installTap(onBus: 0, bufferSize: 256, format: outputFormat) { buffer, _ in
                guard let channel = buffer.floatChannelData?[0], buffer.frameLength > 0 else { return }
                var value = 0.0
                for i in 0..<Int(buffer.frameLength) { value += Double(channel[i] * channel[i]) }
                samples.add(now(), sqrt(value / Double(buffer.frameLength)))
            }
            try engine.start()
            player.scheduleBuffer(segment, at: nil, options: .loops, completionHandler: nil)
            let start = now()
            player.play()
            try await Task.sleep(nanoseconds: 500_000_000)
            let baseline = samples.after(start).filter { $0.1 > 0.001 }
            let duck = now()
            player.volume = 0.25
            try await Task.sleep(nanoseconds: 500_000_000)
            let reduced = samples.after(duck)
            let stop = now()
            player.stop()
            try await Task.sleep(nanoseconds: 500_000_000)
            let stopped = samples.after(stop)
            var row: [String: Any] = ["kind": "realtime_graph_tap", "sample_rate": outputFormat.sampleRate,
                                      "baseline_count": baseline.count, "duck_count": reduced.count,
                                      "stop_count": stopped.count,
                                      "note": "engine output graph tap, not speaker or microphone; played repeated generated voice"]
            if let first = baseline.first { row["play_to_first_tap_nonzero_seconds"] = first.0 - start }
            if let baselineLast = baseline.last {
                row["baseline_rms"] = baselineLast.1
                if let reducedFirst = reduced.first(where: { $0.1 <= baselineLast.1 * 0.3 }) {
                    row["duck_to_low_rms_tap_seconds"] = reducedFirst.0 - duck
                    row["duck_rms"] = reducedFirst.1
                }
            }
            if let silent = stopped.first(where: { $0.1 < 0.00001 }) { row["stop_to_silent_tap_seconds"] = silent.0 - stop }
            report(row)
            player.stop()
            engine.mainMixerNode.removeTap(onBus: 0)
            engine.stop()
        } catch { report(["kind": "realtime_graph_tap", "error": "\(error)"]) }
    }
}
