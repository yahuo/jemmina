import AudioToolbox
import AVFoundation
import Foundation
import os

/// Bounded stereo Float32 ring buffer with high/low water marks to prevent
/// live audio latency drift and absorb network jitter without reallocating
/// on the real-time audio render thread.
final class AudioRingBuffer {
    let capacityFrames: Int
    let highWaterFrames: Int
    let lowWaterFrames: Int

    private struct State {
        var samples: [Float]
        var readIndex: UInt64 = 0
        var writeIndex: UInt64 = 0
        var gathering: Bool = true
        var muted: Bool = false
    }

    private let state: OSAllocatedUnfairLock<State>

    init(sampleRate: Int) {
        let rate = max(sampleRate, 8000)
        self.capacityFrames = max(rate / 4, 1024)
        self.highWaterFrames = max(rate * 80 / 1000, 512)
        self.lowWaterFrames = max(rate * 30 / 1000, 256)
        self.state = OSAllocatedUnfairLock(
            initialState: State(samples: [Float](repeating: 0, count: capacityFrames * 2))
        )
    }

    var isMuted: Bool {
        get { state.withLock { $0.muted } }
        set { state.withLock { $0.muted = newValue } }
    }

    var availableFrames: Int {
        state.withLock { Int($0.writeIndex &- $0.readIndex) }
    }

    func clear() {
        state.withLock { s in
            s.readIndex = s.writeIndex
            s.gathering = true
        }
    }

    func writeInterleavedStereo(_ frames: UnsafePointer<Float>, frameCount: Int) {
        guard frameCount > 0 else { return }
        let cap = capacityFrames
        state.withLock { s in
            let waiting = Int(s.writeIndex &- s.readIndex)
            guard waiting + frameCount <= cap else { return }
            let start = s.writeIndex
            s.samples.withUnsafeMutableBufferPointer { dst in
                guard let base = dst.baseAddress else { return }
                for i in 0..<frameCount {
                    let slot = Int((start &+ UInt64(i)) % UInt64(cap)) * 2
                    base[slot] = frames[i * 2]
                    base[slot + 1] = frames[i * 2 + 1]
                }
            }
            s.writeIndex = start &+ UInt64(frameCount)
        }
    }

    /// Reads `frameCount` frames into separate left/right Float32 channel buffers.
    /// Zero-fills on underrun or when muted.
    func readNonInterleaved(
        left: UnsafeMutablePointer<Float>,
        right: UnsafeMutablePointer<Float>,
        frameCount: Int
    ) {
        guard frameCount > 0 else { return }
        let cap = capacityFrames
        let high = highWaterFrames
        let low = lowWaterFrames

        state.withLock { s in
            var read = s.readIndex
            var waiting = Int(s.writeIndex &- read)
            if waiting > high {
                read &+= UInt64(waiting - low)
                waiting = low
            }
            if s.gathering && waiting < low {
                waiting = 0
            }
            let taken = min(waiting, frameCount)
            s.gathering = taken < frameCount

            if s.muted || taken == 0 {
                left.initialize(repeating: 0, count: frameCount)
                right.initialize(repeating: 0, count: frameCount)
            } else {
                s.samples.withUnsafeBufferPointer { src in
                    guard let base = src.baseAddress else { return }
                    for i in 0..<taken {
                        let slot = Int((read &+ UInt64(i)) % UInt64(cap)) * 2
                        left[i] = base[slot]
                        right[i] = base[slot + 1]
                    }
                }
                if taken < frameCount {
                    (left + taken).initialize(repeating: 0, count: frameCount - taken)
                    (right + taken).initialize(repeating: 0, count: frameCount - taken)
                }
            }
            s.readIndex = read &+ UInt64(taken)
        }
    }
}

/// Plays low-latency stereo PCM through `AVAudioEngine`, supporting both:
/// - macOS Screen Sharing compressed audio (AAC-ELD `'aace'`) decoded via Core Audio `AudioConverter`
/// - Windows RDP uncompressed 16-bit PCM (`rdpsnd`) fed directly to the ring buffer
final class AudioPlaybackPipeline {
    private static let noMoreDataStatus: OSStatus = 0x6E6D6461 // 'nmda'

    private let lock = NSLock()
    private var converter: AudioConverterRef?
    private var ringBuffer: AudioRingBuffer?
    private var engine: AVAudioEngine?
    private var sourceNode: AVAudioSourceNode?
    private var pcmScratch: [Float] = []
    private var maxOutputFrames: Int = 2048
    private var inputChannels: UInt32 = 2
    private var pcmSampleRate: Int = 0
    private var pcmChannels: Int = 0
    private var invalidated = false
    private var engineStarted = false
    private var _isMuted = false
    private var observers: [NSObjectProtocol] = []

    var isMuted: Bool {
        get {
            lock.lock()
            defer { lock.unlock() }
            return _isMuted
        }
        set {
            lock.lock()
            _isMuted = newValue
            ringBuffer?.isMuted = newValue
            lock.unlock()
        }
    }

    deinit {
        invalidate()
    }

    func reset() {
        lock.lock()
        teardownLocked()
        invalidated = false
        lock.unlock()
    }

    func invalidate() {
        lock.lock()
        let wasActive = engine != nil
        invalidated = true
        teardownLocked()
        lock.unlock()
        if wasActive {
            try? AVAudioSession.sharedInstance().setActive(false, options: .notifyOthersOnDeactivation)
        }
    }

    func configure(
        formatID: UInt32,
        sampleRate: Int,
        channels: Int,
        framesPerPacket: Int,
        cookie: Data
    ) {
        guard formatID != 0, sampleRate > 0, channels > 0, !cookie.isEmpty else { return }

        lock.lock()
        defer { lock.unlock() }
        guard !invalidated else { return }

        teardownLocked()

        var inDesc = AudioStreamBasicDescription(
            mSampleRate: Float64(sampleRate),
            mFormatID: formatID,
            mFormatFlags: 0,
            mBytesPerPacket: 0,
            mFramesPerPacket: UInt32(framesPerPacket > 0 ? framesPerPacket : 480),
            mBytesPerFrame: 0,
            mChannelsPerFrame: UInt32(channels),
            mBitsPerChannel: 0,
            mReserved: 0
        )
        var outDesc = AudioStreamBasicDescription(
            mSampleRate: Float64(sampleRate),
            mFormatID: kAudioFormatLinearPCM,
            mFormatFlags: kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked,
            mBytesPerPacket: 8,
            mFramesPerPacket: 1,
            mBytesPerFrame: 8,
            mChannelsPerFrame: 2,
            mBitsPerChannel: 32,
            mReserved: 0
        )

        var newConverter: AudioConverterRef?
        let createStatus = AudioConverterNew(&inDesc, &outDesc, &newConverter)
        guard createStatus == noErr, let newConverter else {
            return
        }

        let cookieStatus: OSStatus = cookie.withUnsafeBytes { raw in
            guard let base = raw.baseAddress else { return kAudio_ParamError }
            return AudioConverterSetProperty(
                newConverter,
                kAudioConverterDecompressionMagicCookie,
                UInt32(cookie.count),
                base
            )
        }
        guard cookieStatus == noErr else {
            AudioConverterDispose(newConverter)
            return
        }

        guard setupEngineLocked(sampleRate: sampleRate) else {
            AudioConverterDispose(newConverter)
            return
        }

        maxOutputFrames = max(framesPerPacket, 2048)
        inputChannels = UInt32(channels)
        pcmScratch = [Float](repeating: 0, count: maxOutputFrames * 2)
        converter = newConverter
        installObserversLocked()
        startEngineIfNeededLocked()
    }

    /// Configures direct 16-bit little-endian PCM playback (used by Windows RDP `rdpsnd`).
    func configurePCM(sampleRate: Int, channels: Int, bitsPerSample: Int) {
        guard sampleRate >= 8000, (channels == 1 || channels == 2), bitsPerSample == 16 else {
            return
        }
        lock.lock()
        defer { lock.unlock() }
        guard !invalidated else { return }
        if engine != nil && converter == nil && pcmSampleRate == sampleRate && pcmChannels == channels {
            return
        }

        teardownLocked()
        guard setupEngineLocked(sampleRate: sampleRate) else { return }
        pcmSampleRate = sampleRate
        pcmChannels = channels
        installObserversLocked()
        startEngineIfNeededLocked()
    }

    /// Converts interleaved signed 16-bit LE PCM (mono or stereo) to stereo Float32 and enqueues it.
    func enqueuePCM16(bytes: UnsafePointer<UInt8>, length: Int) {
        guard length > 0 else { return }
        lock.lock()
        defer { lock.unlock() }
        guard !invalidated, let ringBuffer, pcmChannels == 1 || pcmChannels == 2 else { return }

        let bytesPerFrame = pcmChannels * 2
        let frameCount = length / bytesPerFrame
        guard frameCount > 0 else { return }

        if !engineStarted {
            startEngineIfNeededLocked()
        }

        let neededFloats = frameCount * 2
        if pcmScratch.count < neededFloats {
            pcmScratch = [Float](repeating: 0, count: neededFloats)
        }
        let scale: Float = 1.0 / 32768.0
        pcmScratch.withUnsafeMutableBufferPointer { outBuf in
            guard let dst = outBuf.baseAddress else { return }
            if pcmChannels == 2 {
                for i in 0..<frameCount {
                    let off = i * 4
                    let l = Int16(bitPattern: UInt16(bytes[off]) | (UInt16(bytes[off + 1]) << 8))
                    let r = Int16(bitPattern: UInt16(bytes[off + 2]) | (UInt16(bytes[off + 3]) << 8))
                    dst[i * 2] = Float(l) * scale
                    dst[i * 2 + 1] = Float(r) * scale
                }
            } else {
                for i in 0..<frameCount {
                    let off = i * 2
                    let s = Int16(bitPattern: UInt16(bytes[off]) | (UInt16(bytes[off + 1]) << 8))
                    let sample = Float(s) * scale
                    dst[i * 2] = sample
                    dst[i * 2 + 1] = sample
                }
            }
            ringBuffer.writeInterleavedStereo(dst, frameCount: frameCount)
        }
    }

    private func setupEngineLocked(sampleRate: Int) -> Bool {
        guard let renderFormat = AVAudioFormat(
            commonFormat: .pcmFormatFloat32,
            sampleRate: Double(sampleRate),
            channels: 2,
            interleaved: false
        ) else {
            return false
        }

        let ring = AudioRingBuffer(sampleRate: sampleRate)
        ring.isMuted = _isMuted

        let newEngine = AVAudioEngine()
        let node = AVAudioSourceNode(format: renderFormat) { _, _, frameCount, audioBufferList -> OSStatus in
            let abl = UnsafeMutableAudioBufferListPointer(audioBufferList)
            guard abl.count >= 2,
                  let leftPtr = abl[0].mData?.assumingMemoryBound(to: Float.self),
                  let rightPtr = abl[1].mData?.assumingMemoryBound(to: Float.self) else {
                return noErr
            }
            let count = Int(frameCount)
            ring.readNonInterleaved(left: leftPtr, right: rightPtr, frameCount: count)
            let bytes = UInt32(count * MemoryLayout<Float>.size)
            abl[0].mDataByteSize = bytes
            abl[1].mDataByteSize = bytes
            return noErr
        }

        newEngine.attach(node)
        newEngine.connect(node, to: newEngine.mainMixerNode, format: renderFormat)

        let session = AVAudioSession.sharedInstance()
        try? session.setCategory(.playback, mode: .default, options: [.mixWithOthers])
        try? session.setPreferredIOBufferDuration(0.01)
        try? session.setActive(true)

        ringBuffer = ring
        engine = newEngine
        sourceNode = node
        engineStarted = false
        return true
    }

    func enqueuePacket(bytes: UnsafePointer<UInt8>, length: Int) {
        guard length > 0 else { return }

        lock.lock()
        defer { lock.unlock() }
        guard !invalidated, let converter, let ringBuffer else { return }

        if !engineStarted {
            startEngineIfNeededLocked()
        }

        var ctx = DecodeContext(
            data: UnsafeMutableRawPointer(mutating: bytes),
            size: UInt32(length),
            channels: inputChannels,
            packetDesc: AudioStreamPacketDescription(
                mStartOffset: 0,
                mVariableFramesInPacket: 0,
                mDataByteSize: UInt32(length)
            ),
            consumed: false
        )

        var outputFrames = UInt32(maxOutputFrames)
        let status: OSStatus = pcmScratch.withUnsafeMutableBytes { raw in
            var bufferList = AudioBufferList(
                mNumberBuffers: 1,
                mBuffers: AudioBuffer(
                    mNumberChannels: 2,
                    mDataByteSize: UInt32(raw.count),
                    mData: raw.baseAddress
                )
            )
            return withUnsafeMutablePointer(to: &ctx) { ctxPtr in
                AudioConverterFillComplexBuffer(
                    converter,
                    Self.converterInputProc,
                    ctxPtr,
                    &outputFrames,
                    &bufferList,
                    nil
                )
            }
        }

        if (status == noErr || status == Self.noMoreDataStatus), outputFrames > 0 {
            pcmScratch.withUnsafeBufferPointer { buf in
                if let base = buf.baseAddress {
                    ringBuffer.writeInterleavedStereo(base, frameCount: Int(outputFrames))
                }
            }
        }
    }

    // MARK: - Private

    private struct DecodeContext {
        var data: UnsafeMutableRawPointer
        var size: UInt32
        var channels: UInt32
        var packetDesc: AudioStreamPacketDescription
        var consumed: Bool
    }

    private static let converterInputProc: AudioConverterComplexInputDataProc = {
        _, ioNumberDataPackets, ioData, outDataPacketDescription, inUserData in
        guard let inUserData else {
            ioNumberDataPackets.pointee = 0
            return AudioPlaybackPipeline.noMoreDataStatus
        }
        let ctx = inUserData.assumingMemoryBound(to: DecodeContext.self)
        if ctx.pointee.consumed {
            ioNumberDataPackets.pointee = 0
            return AudioPlaybackPipeline.noMoreDataStatus
        }
        ctx.pointee.consumed = true
        ioNumberDataPackets.pointee = 1
        ioData.pointee.mNumberBuffers = 1
        ioData.pointee.mBuffers.mNumberChannels = ctx.pointee.channels
        ioData.pointee.mBuffers.mData = ctx.pointee.data
        ioData.pointee.mBuffers.mDataByteSize = ctx.pointee.size
        if let outDesc = outDataPacketDescription {
            outDesc.pointee = UnsafeMutablePointer<AudioStreamPacketDescription>(
                OpaquePointer(
                    UnsafeRawPointer(ctx).advanced(by: MemoryLayout<DecodeContext>.offset(of: \.packetDesc)!)
                )
            )
        }
        return noErr
    }

    private func startEngineIfNeededLocked() {
        guard let engine, !engine.isRunning else {
            engineStarted = engine?.isRunning ?? false
            return
        }
        do {
            try engine.start()
            engineStarted = true
        } catch {
            engineStarted = false
        }
    }

    private func installObserversLocked() {
        let nc = NotificationCenter.default
        let interruption = nc.addObserver(
            forName: AVAudioSession.interruptionNotification,
            object: nil,
            queue: nil
        ) { [weak self] note in
            guard let self,
                  let typeRaw = note.userInfo?[AVAudioSessionInterruptionTypeKey] as? UInt,
                  let type = AVAudioSession.InterruptionType(rawValue: typeRaw) else {
                return
            }
            self.lock.lock()
            defer { self.lock.unlock() }
            guard !self.invalidated else { return }
            if type == .began {
                self.engine?.pause()
                self.engineStarted = false
            } else if type == .ended {
                try? AVAudioSession.sharedInstance().setActive(true)
                self.ringBuffer?.clear()
                self.startEngineIfNeededLocked()
            }
        }
        let configChange = nc.addObserver(
            forName: .AVAudioEngineConfigurationChange,
            object: engine,
            queue: nil
        ) { [weak self] _ in
            guard let self else { return }
            self.lock.lock()
            defer { self.lock.unlock() }
            guard !self.invalidated else { return }
            self.ringBuffer?.clear()
            self.startEngineIfNeededLocked()
        }
        observers = [interruption, configChange]
    }

    private func teardownLocked() {
        for obs in observers {
            NotificationCenter.default.removeObserver(obs)
        }
        observers.removeAll()
        engine?.stop()
        if let node = sourceNode {
            engine?.detach(node)
        }
        sourceNode = nil
        engine = nil
        engineStarted = false
        ringBuffer?.clear()
        ringBuffer = nil
        if let converter {
            AudioConverterDispose(converter)
            self.converter = nil
        }
        pcmSampleRate = 0
        pcmChannels = 0
        pcmScratch.removeAll()
    }
}
