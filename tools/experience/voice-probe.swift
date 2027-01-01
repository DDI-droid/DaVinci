import Foundation
import AVFoundation

let sentences = [
    "Make that a bit bigger.", "Put the three photos in a row.",
    "Move the blue box to the left.", "What did I write there?",
    "Make this circle into a sun.", "No, make it blue instead.",
    "Is the clock finished yet?", "Move it down a little.",
    "Can you read the small note?", "Make the ball bounce slower.",
    "Put a circle here.", "Make the graph wider.",
    "Use last year's numbers for B.", "What is two plus two?",
    "Align these along the top.", "Make the sun rise when I tap it.",
    "Change that word to hello.", "Show me what changed.",
    "Stop the clock work.", "Tell me when everything is done."
]

func now() -> Double { ProcessInfo.processInfo.systemUptime }
func output(_ object: [String: Any]) {
    if let data = try? JSONSerialization.data(withJSONObject: object, options: [.sortedKeys]),
       let line = String(data: data, encoding: .utf8) { print(line); fflush(stdout) }
}

@main struct VoiceProbe {
    @MainActor static func main() async {
        let voices = ["en-US", "en-GB", "en-AU"].compactMap { AVSpeechSynthesisVoice(language: $0) }
        guard !voices.isEmpty else { output(["error": "no installed English voice"]); return }
        output(["kind": "machine", "host": ProcessInfo.processInfo.hostName,
                "os": ProcessInfo.processInfo.operatingSystemVersionString,
                "voices": voices.map(\.identifier)])
        let synth = AVSpeechSynthesizer()
        for (index, sentence) in sentences.enumerated() {
            let voice = voices[index % voices.count]
            let utterance = AVSpeechUtterance(string: sentence)
            utterance.voice = voice
            let start = now()
            var firstBuffer: Double?
            var firstNonzero: Double?
            var done = false
            var frames: UInt64 = 0
            var recording: AVAudioFile?
            let audioURL = URL(fileURLWithPath: NSTemporaryDirectory()).appendingPathComponent("voice-mix-probe.caf")
            synth.write(utterance) { buffer in
                guard let pcm = buffer as? AVAudioPCMBuffer else { return }
                if pcm.frameLength == 0 { done = true; return }
                if firstBuffer == nil {
                    firstBuffer = now() - start
                    if index == 0 { recording = try? AVAudioFile(forWriting: audioURL, settings: pcm.format.settings) }
                }
                if index == 0 { try? recording?.write(from: pcm) }
                if firstNonzero == nil, let channel = pcm.floatChannelData?[0] {
                    for i in 0..<Int(pcm.frameLength) where abs(channel[i]) > 0.0001 {
                        firstNonzero = now() - start
                        break
                    }
                }
                frames += UInt64(pcm.frameLength)
            }
            for _ in 0..<400 {
                if done { break }
                try? await Task.sleep(nanoseconds: 50_000_000)
            }
            var row: [String: Any] = ["kind": "voice", "index": index + 1, "sentence": sentence,
                                      "voice": voice.identifier, "complete": done, "frames": frames]
            if let value = firstBuffer { row["first_buffer_seconds"] = value }
            if let value = firstNonzero { row["first_nonzero_buffer_seconds"] = value }
            output(row)
            if !done { output(["error": "voice callback timed out"]); break }
            recording = nil
            if index == 0 { testMixer(audioURL) }
        }
    }

    static func testMixer(_ url: URL) {
        do {
            let file = try AVAudioFile(forReading: url)
            let format = file.processingFormat
            guard let source = AVAudioPCMBuffer(pcmFormat: format, frameCapacity: AVAudioFrameCount(file.length)) else { return }
            try file.read(into: source)
            guard let samples = source.floatChannelData else { throw NSError(domain: "no float audio", code: 1) }
            let quantum = 512
            var bestStart = 0
            var bestEnergy: Float = 0
            for start in stride(from: 0, to: Int(source.frameLength) - quantum, by: quantum) {
                var energy: Float = 0
                for i in 0..<quantum { energy += samples[0][start + i] * samples[0][start + i] }
                if energy > bestEnergy { bestEnergy = energy; bestStart = start }
            }
            guard bestEnergy > 0, let segment = AVAudioPCMBuffer(pcmFormat: format, frameCapacity: AVAudioFrameCount(quantum)), let segmentSamples = segment.floatChannelData else {
                throw NSError(domain: "no voiced segment", code: 2)
            }
            segment.frameLength = AVAudioFrameCount(quantum)
            for c in 0..<Int(format.channelCount) {
                for i in 0..<quantum { segmentSamples[c][i] = samples[c][bestStart + i] }
            }
            let engine = AVAudioEngine()
            let player = AVAudioPlayerNode()
            engine.attach(player)
            engine.connect(player, to: engine.mainMixerNode, format: format)
            try engine.enableManualRenderingMode(.offline, format: format, maximumFrameCount: 512)
            try engine.start()
            player.scheduleBuffer(segment, at: nil, options: .loops)
            player.play()
            guard let rendered = AVAudioPCMBuffer(pcmFormat: format, frameCapacity: 512) else { return }
            func rms() -> Double {
                guard let channel = rendered.floatChannelData?[0], rendered.frameLength > 0 else { return 0 }
                var energy = 0.0
                for i in 0..<Int(rendered.frameLength) { energy += Double(channel[i] * channel[i]) }
                return sqrt(energy / Double(rendered.frameLength))
            }
            for _ in 0..<4 { _ = try engine.renderOffline(512, to: rendered) }
            let baseline = rms()
            let duckStart = now()
            player.volume = 0.25
            _ = try engine.renderOffline(512, to: rendered)
            let duckFirst = rms()
            _ = try engine.renderOffline(512, to: rendered)
            let duckSecond = rms()
            let duckEnd = now()
            let stopStart = now()
            player.stop()
            _ = try engine.renderOffline(512, to: rendered)
            let stopped = rms()
            let stopEnd = now()
            output(["kind": "offline_mixer", "duck_control_and_two_renders_seconds": duckEnd - duckStart,
                    "stop_control_and_render_seconds": stopEnd - stopStart,
                    "quantum_seconds": 512.0 / format.sampleRate, "baseline_rms": baseline,
                    "duck_first_rms": duckFirst, "duck_second_rms": duckSecond, "stopped_rms": stopped,
                    "note": "offline simulated output; not physical audible latency"])
            engine.stop()
        } catch { output(["kind": "offline_mixer", "error": "\(error)"]) }
    }
}
