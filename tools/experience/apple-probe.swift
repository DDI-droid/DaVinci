import Foundation
import AVFoundation
import Speech

// This probe never opens a microphone or permits server recognition.
let origin = ProcessInfo.processInfo.systemUptime
func stamp(_ message: String) {
    print(String(format: "%.3f %@", ProcessInfo.processInfo.systemUptime - origin, message))
    fflush(stdout)
}

@main struct Probe {
    @MainActor static func main() async {
        stamp("machine=\(ProcessInfo.processInfo.hostName) os=\(ProcessInfo.processInfo.operatingSystemVersionString)")
        guard let voice = AVSpeechSynthesisVoice(language: "en-US") else {
            stamp("voice unavailable")
            return
        }
        stamp("voice=\(voice.identifier)")
        let synth = AVSpeechSynthesizer()
        let utterance = AVSpeechUtterance(string: "Please move the blue box to the left and make the circle larger.")
        utterance.voice = voice
        let fileURL = URL(fileURLWithPath: NSTemporaryDirectory()).appendingPathComponent("experience-probe.caf")
        var file: AVAudioFile?
        let ready = DispatchSemaphore(value: 0)
        let started = ProcessInfo.processInfo.systemUptime
        var first = true
        synth.write(utterance) { buffer in
            guard let pcm = buffer as? AVAudioPCMBuffer else { return }
            if pcm.frameLength == 0 { ready.signal(); return }
            if first {
                first = false
                stamp(String(format: "first voice buffer=%.3fs", ProcessInfo.processInfo.systemUptime - started))
                do { file = try AVAudioFile(forWriting: fileURL, settings: pcm.format.settings) }
                catch { stamp("voice file error: \(error)"); ready.signal(); return }
            }
            do { try file?.write(from: pcm) } catch { stamp("voice write error: \(error)") }
        }
        var completed = false
        for _ in 0..<600 {
            if ready.wait(timeout: .now()) == .success { completed = true; break }
            try? await Task.sleep(nanoseconds: 50_000_000)
        }
        guard completed, file != nil else {
            stamp("voice buffer timeout or failure")
            return
        }
        file = nil
        do {
            let source = try AVAudioFile(forReading: fileURL)
            if #available(macOS 26.0, *) {
                await analyzerProbe(source: source)
            } else { stamp("SpeechAnalyzer unavailable on this macOS") }
            source.framePosition = 0
            await legacyProbe(source: source)
        } catch { stamp("audio error: \(error)") }
    }

    @available(macOS 26.0, *)
    static func analyzerProbe(source: AVAudioFile) async {
        stamp("SpeechAnalyzer available=\(SpeechTranscriber.isAvailable)")
        guard SpeechTranscriber.isAvailable else { return }
        let locale = Locale(identifier: "en-US")
        let installed = await SpeechTranscriber.installedLocales
        guard installed.contains(where: { $0.identifier.replacingOccurrences(of: "-", with: "_").lowercased() == "en_us" }) else {
            stamp("SpeechAnalyzer en-US assets not installed; not downloading")
            return
        }
        let transcriber = SpeechTranscriber(locale: locale, preset: .progressiveTranscription)
        let analyzer = SpeechAnalyzer(modules: [transcriber])
        guard let format = await SpeechAnalyzer.bestAvailableAudioFormat(compatibleWith: [transcriber], considering: source.processingFormat) else {
            stamp("SpeechAnalyzer no compatible audio format")
            return
        }
        guard let converter = AVAudioConverter(from: source.processingFormat, to: format) else {
            stamp("SpeechAnalyzer converter unavailable")
            return
        }
        let (stream, continuation) = AsyncStream<AnalyzerInput>.makeStream()
        let start = ProcessInfo.processInfo.systemUptime
        let results = Task {
            do {
                var partial = false
                for try await result in transcriber.results {
                    let text = String(result.text.characters)
                    if !text.isEmpty && !partial {
                        partial = true
                        stamp(String(format: "SpeechAnalyzer first partial=%.3fs", ProcessInfo.processInfo.systemUptime - start))
                    }
                    if result.isFinal { stamp("SpeechAnalyzer final: \(text)") }
                }
            } catch { stamp("SpeechAnalyzer results error: \(error)") }
        }
        do {
            try await analyzer.start(inputSequence: stream)
            while source.framePosition < source.length {
                let capacity = AVAudioFrameCount(source.processingFormat.sampleRate / 10)
                guard let input = AVAudioPCMBuffer(pcmFormat: source.processingFormat, frameCapacity: capacity) else { break }
                try source.read(into: input)
                if input.frameLength == 0 { break }
                let outputCapacity = AVAudioFrameCount(ceil(Double(input.frameLength) * format.sampleRate / source.processingFormat.sampleRate)) + 32
                guard let output = AVAudioPCMBuffer(pcmFormat: format, frameCapacity: outputCapacity) else { break }
                var supplied = false
                var conversionError: NSError?
                converter.convert(to: output, error: &conversionError) { _, status in
                    if supplied { status.pointee = .noDataNow; return nil }
                    supplied = true
                    status.pointee = .haveData
                    return input
                }
                if let conversionError { throw conversionError }
                if output.frameLength > 0 { continuation.yield(AnalyzerInput(buffer: output)) }
                try await Task.sleep(nanoseconds: UInt64(Double(input.frameLength) / source.processingFormat.sampleRate * 1_000_000_000))
            }
            continuation.finish()
            try await analyzer.finalizeAndFinishThroughEndOfInput()
            await results.value
        } catch {
            continuation.finish()
            results.cancel()
            stamp("SpeechAnalyzer error: \(error)")
        }
    }

    @MainActor static func legacyProbe(source: AVAudioFile) async {
        let authorization = SFSpeechRecognizer.authorizationStatus()
        stamp("SFSpeech authorization before request=\(authorization.rawValue)")
        var response: SFSpeechRecognizerAuthorizationStatus? = authorization == .notDetermined ? nil : authorization
        if authorization == .notDetermined {
            SFSpeechRecognizer.requestAuthorization { status in
                Task { @MainActor in response = status }
            }
            for _ in 0..<200 {
                if response != nil { break }
                try? await Task.sleep(nanoseconds: 50_000_000)
            }
        }
        guard let status = response else {
            stamp("SFSpeech authorization unanswered; unattended recognition closed")
            return
        }
        stamp("SFSpeech authorization=\(status.rawValue)")
        guard status == .authorized, let recognizer = SFSpeechRecognizer(locale: Locale(identifier: "en-US")) else { return }
        stamp("SFSpeech on-device=\(recognizer.supportsOnDeviceRecognition) available=\(recognizer.isAvailable)")
        guard recognizer.supportsOnDeviceRecognition, recognizer.isAvailable else { return }
        let request = SFSpeechAudioBufferRecognitionRequest()
        request.requiresOnDeviceRecognition = true
        request.shouldReportPartialResults = true
        let start = ProcessInfo.processInfo.systemUptime
        let finished = DispatchSemaphore(value: 0)
        var partial = false
        let task = recognizer.recognitionTask(with: request) { result, error in
            if let result {
                let text = result.bestTranscription.formattedString
                if !text.isEmpty && !partial {
                    partial = true
                    stamp(String(format: "SFSpeech first partial=%.3fs", ProcessInfo.processInfo.systemUptime - start))
                }
                if result.isFinal { stamp("SFSpeech final: \(text)"); finished.signal() }
            }
            if let error { stamp("SFSpeech error: \(error)"); finished.signal() }
        }
        do {
            while source.framePosition < source.length {
                let count = AVAudioFrameCount(source.processingFormat.sampleRate / 10)
                guard let buffer = AVAudioPCMBuffer(pcmFormat: source.processingFormat, frameCapacity: count) else { break }
                try source.read(into: buffer)
                if buffer.frameLength == 0 { break }
                request.append(buffer)
                try await Task.sleep(nanoseconds: UInt64(Double(buffer.frameLength) / source.processingFormat.sampleRate * 1_000_000_000))
            }
            request.endAudio()
            if finished.wait(timeout: .now() + 20) == .timedOut { stamp("SFSpeech final timeout") }
        } catch { stamp("SFSpeech audio error: \(error)") }
        task.cancel()
    }
}
