import AVFoundation
import CoreMedia
import Foundation
import UIKit

/// Thread-safe video decode & display pipeline backed by `AVSampleBufferDisplayLayer`
/// and iOS 17's `sampleBufferRenderer`.
final class VideoDisplayPipeline {
    enum Codec {
        case hevc
        case h264
    }

    let displayLayer: AVSampleBufferDisplayLayer

    private let lock = NSLock()
    private var _onRequestKeyframe: (() -> Void)?
    var onRequestKeyframe: (() -> Void)? {
        get {
            lock.lock()
            defer { lock.unlock() }
            return _onRequestKeyframe
        }
        set {
            lock.lock()
            _onRequestKeyframe = newValue
            lock.unlock()
        }
    }
    private var formatDescription: CMVideoFormatDescription?
    private var lastParameterSets: [Data] = []
    private var lastCodec: Codec?
    private var waitingForKeyframe = true
    private var invalidated = false
    private var lastKeyframeRequestTime: CFAbsoluteTime = 0
    private var frameCounter: Int64 = 0

    init(displayLayer: AVSampleBufferDisplayLayer = AVSampleBufferDisplayLayer()) {
        self.displayLayer = displayLayer
        displayLayer.videoGravity = .resizeAspect
        displayLayer.backgroundColor = UIColor.black.cgColor
    }

    func reset() {
        lock.lock()
        invalidated = false
        formatDescription = nil
        lastParameterSets = []
        lastCodec = nil
        waitingForKeyframe = true
        frameCounter = 0
        lock.unlock()
        displayLayer.sampleBufferRenderer.flush()
    }

    func invalidate() {
        lock.lock()
        invalidated = true
        _onRequestKeyframe = nil
        lock.unlock()
        displayLayer.sampleBufferRenderer.flush()
    }

    /// Configures AppleHP HEVC/H.264 format from 4-byte length-prefixed parameter sets.
    func configureAppleHP(codec: Codec, lengthPrefixedParameterSets data: Data) {
        guard let sets = VideoCodecUtils.parseLengthPrefixedParameterSets(data), !sets.isEmpty else {
            return
        }
        lock.lock()
        if sets != lastParameterSets || lastCodec != codec {
            if let desc = makeFormatDescription(codec: codec, parameterSets: sets) {
                formatDescription = desc
                lastParameterSets = sets
                lastCodec = codec
                waitingForKeyframe = true
            }
        }
        lock.unlock()
    }

    /// Enqueues an AppleHP length-prefixed video unit (already HVCC/AVCC formatted).
    /// Copies bytes synchronously before returning.
    func enqueueAppleHPUnit(
        bytes: UnsafePointer<UInt8>,
        length: Int,
        isSync: Bool,
        discontinuity: Bool
    ) {
        guard length > 0 else { return }
        let payload = Data(bytes: bytes, count: length)

        lock.lock()
        if invalidated {
            lock.unlock()
            return
        }
        let renderer = displayLayer.sampleBufferRenderer
        if discontinuity || renderer.status == .failed || renderer.requiresFlushToResumeDecoding {
            renderer.flush()
            waitingForKeyframe = true
            maybeRequestKeyframeLocked()
        }
        if waitingForKeyframe {
            if !isSync {
                lock.unlock()
                return
            }
            waitingForKeyframe = false
        }
        guard let desc = formatDescription else {
            waitingForKeyframe = true
            maybeRequestKeyframeLocked()
            lock.unlock()
            return
        }
        let ok = enqueueAVCCPayloadLocked(payload, formatDescription: desc, isSync: isSync)
        if !ok {
            renderer.flush()
            waitingForKeyframe = true
            maybeRequestKeyframeLocked()
        }
        lock.unlock()
    }

    /// Configures gliff H.264 format from `StreamConfig.extradata` (Annex B or AVCC `avcC`).
    func configureGliffH264(extradata: Data) {
        guard let parsed = VideoCodecUtils.parseH264Extradata(extradata) else { return }
        let combined = parsed.sps + parsed.pps
        lock.lock()
        if !invalidated, combined != lastParameterSets || lastCodec != .h264 {
            if let desc = makeFormatDescription(codec: .h264, parameterSets: combined) {
                formatDescription = desc
                lastParameterSets = combined
                lastCodec = .h264
                waitingForKeyframe = true
            }
        }
        lock.unlock()
    }

    /// Enqueues a gliff H.264 Annex B frame (extracting inline SPS/PPS and converting to AVCC).
    /// Copies bytes synchronously before returning.
    func enqueueGliffH264Frame(bytes: UnsafePointer<UInt8>, length: Int, isKeyframe: Bool) {
        guard length > 0 else { return }
        let raw = Data(bytes: bytes, count: length)
        let parsed = VideoCodecUtils.convertH264AnnexBToAVCC(raw)

        lock.lock()
        if invalidated {
            lock.unlock()
            return
        }
        let renderer = displayLayer.sampleBufferRenderer
        if renderer.status == .failed || renderer.requiresFlushToResumeDecoding {
            renderer.flush()
            waitingForKeyframe = true
            maybeRequestKeyframeLocked()
        }

        if !parsed.sps.isEmpty && !parsed.pps.isEmpty {
            let combined = parsed.sps + parsed.pps
            if combined != lastParameterSets || lastCodec != .h264 {
                if let desc = makeFormatDescription(codec: .h264, parameterSets: combined) {
                    formatDescription = desc
                    lastParameterSets = combined
                    lastCodec = .h264
                }
            }
        }

        let effectiveSync = isKeyframe || parsed.containsIDR
        if waitingForKeyframe {
            if !effectiveSync || formatDescription == nil {
                maybeRequestKeyframeLocked()
                lock.unlock()
                return
            }
            waitingForKeyframe = false
        }

        guard let desc = formatDescription, !parsed.avccData.isEmpty else {
            lock.unlock()
            return
        }

        let ok = enqueueAVCCPayloadLocked(parsed.avccData, formatDescription: desc, isSync: effectiveSync)
        if !ok {
            renderer.flush()
            waitingForKeyframe = true
            maybeRequestKeyframeLocked()
        }
        lock.unlock()
    }

    func markNeedsKeyframe() {
        lock.lock()
        displayLayer.sampleBufferRenderer.flush()
        waitingForKeyframe = true
        maybeRequestKeyframeLocked()
        lock.unlock()
    }

    private func maybeRequestKeyframeLocked() {
        let now = CFAbsoluteTimeGetCurrent()
        if now - lastKeyframeRequestTime >= 1.0 {
            lastKeyframeRequestTime = now
            let cb = _onRequestKeyframe
            DispatchQueue.global(qos: .userInitiated).async {
                cb?()
            }
        }
    }

    private func makeFormatDescription(
        codec: Codec,
        parameterSets: [Data]
    ) -> CMVideoFormatDescription? {
        var sizes: [Int] = []
        sizes.reserveCapacity(parameterSets.count)
        for set in parameterSets {
            sizes.append(set.count)
        }

        var formatDesc: CMVideoFormatDescription?
        let status: OSStatus = withArrayOfUnsafeBytePointers(parameterSets) { pointers in
            switch codec {
            case .hevc:
                return CMVideoFormatDescriptionCreateFromHEVCParameterSets(
                    allocator: kCFAllocatorDefault,
                    parameterSetCount: parameterSets.count,
                    parameterSetPointers: pointers,
                    parameterSetSizes: sizes,
                    nalUnitHeaderLength: 4,
                    extensions: nil,
                    formatDescriptionOut: &formatDesc
                )
            case .h264:
                return CMVideoFormatDescriptionCreateFromH264ParameterSets(
                    allocator: kCFAllocatorDefault,
                    parameterSetCount: parameterSets.count,
                    parameterSetPointers: pointers,
                    parameterSetSizes: sizes,
                    nalUnitHeaderLength: 4,
                    formatDescriptionOut: &formatDesc
                )
            }
        }
        return status == noErr ? formatDesc : nil
    }

    private func enqueueAVCCPayloadLocked(
        _ payload: Data,
        formatDescription: CMVideoFormatDescription,
        isSync: Bool
    ) -> Bool {
        let length = payload.count
        var blockBuffer: CMBlockBuffer?
        let createStatus = CMBlockBufferCreateWithMemoryBlock(
            allocator: kCFAllocatorDefault,
            memoryBlock: nil,
            blockLength: length,
            blockAllocator: kCFAllocatorDefault,
            customBlockSource: nil,
            offsetToData: 0,
            dataLength: length,
            flags: 0,
            blockBufferOut: &blockBuffer
        )
        guard createStatus == kCMBlockBufferNoErr, let blockBuffer else {
            return false
        }

        let replaceStatus: OSStatus = payload.withUnsafeBytes { raw in
            guard let base = raw.baseAddress else { return kCMBlockBufferBadLengthParameterErr }
            return CMBlockBufferReplaceDataBytes(
                with: base,
                blockBuffer: blockBuffer,
                offsetIntoDestination: 0,
                dataLength: length
            )
        }
        guard replaceStatus == kCMBlockBufferNoErr else {
            return false
        }

        frameCounter += 1
        var timing = CMSampleTimingInfo(
            duration: .invalid,
            presentationTimeStamp: CMTime(value: frameCounter, timescale: 60),
            decodeTimeStamp: .invalid
        )
        var sampleSize = length
        var sampleBuffer: CMSampleBuffer?
        let sampleStatus = CMSampleBufferCreateReady(
            allocator: kCFAllocatorDefault,
            dataBuffer: blockBuffer,
            formatDescription: formatDescription,
            sampleCount: 1,
            sampleTimingEntryCount: 1,
            sampleTimingArray: &timing,
            sampleSizeEntryCount: 1,
            sampleSizeArray: &sampleSize,
            sampleBufferOut: &sampleBuffer
        )
        guard sampleStatus == noErr, let sampleBuffer else {
            return false
        }

        if let attachments = CMSampleBufferGetSampleAttachmentsArray(sampleBuffer, createIfNecessary: true) {
            let dict = unsafeBitCast(CFArrayGetValueAtIndex(attachments, 0), to: CFMutableDictionary.self)
            CFDictionarySetValue(
                dict,
                Unmanaged.passUnretained(kCMSampleAttachmentKey_DisplayImmediately).toOpaque(),
                Unmanaged.passUnretained(kCFBooleanTrue).toOpaque()
            )
            if !isSync {
                CFDictionarySetValue(
                    dict,
                    Unmanaged.passUnretained(kCMSampleAttachmentKey_NotSync).toOpaque(),
                    Unmanaged.passUnretained(kCFBooleanTrue).toOpaque()
                )
            }
        }

        let renderer = displayLayer.sampleBufferRenderer
        if renderer.status == .failed {
            return false
        }
        renderer.enqueue(sampleBuffer)
        return renderer.status != .failed
    }
}

private func withArrayOfUnsafeBytePointers<R>(
    _ buffers: [Data],
    _ body: ([UnsafePointer<UInt8>]) -> R
) -> R {
    var pointers: [UnsafePointer<UInt8>] = []
    pointers.reserveCapacity(buffers.count)

    func recurse(_ index: Int) -> R {
        if index == buffers.count {
            return body(pointers)
        }
        return buffers[index].withUnsafeBytes { raw in
            let ptr = raw.bindMemory(to: UInt8.self).baseAddress!
            pointers.append(ptr)
            return recurse(index + 1)
        }
    }

    return recurse(0)
}
