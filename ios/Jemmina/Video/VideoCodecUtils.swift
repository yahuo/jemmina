import Foundation

enum VideoCodecUtils {
    struct H264AnnexBResult: Equatable {
        var sps: [Data]
        var pps: [Data]
        var avccData: Data
        var containsIDR: Bool
    }

    /// Parses 4-byte big-endian length-prefixed NAL parameter sets (as delivered
    /// by AppleHP `on_video_format`). Returns nil if the buffer is malformed.
    static func parseLengthPrefixedParameterSets(_ data: Data) -> [Data]? {
        var result: [Data] = []
        var offset = 0
        let count = data.count
        while offset < count {
            guard count - offset >= 4 else { return nil }
            let b0 = UInt32(data[data.index(data.startIndex, offsetBy: offset)])
            let b1 = UInt32(data[data.index(data.startIndex, offsetBy: offset + 1)])
            let b2 = UInt32(data[data.index(data.startIndex, offsetBy: offset + 2)])
            let b3 = UInt32(data[data.index(data.startIndex, offsetBy: offset + 3)])
            let length = Int((b0 << 24) | (b1 << 16) | (b2 << 8) | b3)
            offset += 4
            guard length > 0, length <= count - offset else { return nil }
            let start = data.index(data.startIndex, offsetBy: offset)
            let end = data.index(start, offsetBy: length)
            result.append(Data(data[start..<end]))
            offset += length
        }
        return result
    }

    /// Converts an H.264 Annex B byte stream (3- or 4-byte start codes) into
    /// 4-byte length-prefixed AVCC payload while extracting inline SPS (type 7)
    /// and PPS (type 8) NALUs and stripping AUD (type 9) NALUs.
    static func convertH264AnnexBToAVCC(_ data: Data) -> H264AnnexBResult {
        var sps: [Data] = []
        var pps: [Data] = []
        var avcc = Data()
        avcc.reserveCapacity(data.count + 16)
        var containsIDR = false

        data.withUnsafeBytes { raw in
            guard let base = raw.bindMemory(to: UInt8.self).baseAddress else { return }
            let total = raw.count
            var i = 0

            func startCodeLength(at pos: Int) -> Int {
                if pos + 3 < total && base[pos] == 0 && base[pos + 1] == 0 && base[pos + 2] == 0 && base[pos + 3] == 1 {
                    return 4
                }
                if pos + 2 < total && base[pos] == 0 && base[pos + 1] == 0 && base[pos + 2] == 1 {
                    return 3
                }
                return 0
            }

            // Advance to first start code.
            while i < total && startCodeLength(at: i) == 0 {
                i += 1
            }

            while i < total {
                let scLen = startCodeLength(at: i)
                guard scLen > 0 else { break }
                let nalStart = i + scLen
                var j = nalStart
                while j < total && startCodeLength(at: j) == 0 {
                    j += 1
                }
                let nalLen = j - nalStart
                if nalLen > 0 {
                    let nalType = base[nalStart] & 0x1F
                    switch nalType {
                    case 7:
                        sps.append(Data(bytes: base + nalStart, count: nalLen))
                    case 8:
                        pps.append(Data(bytes: base + nalStart, count: nalLen))
                    case 9:
                        // Strip Access Unit Delimiter.
                        break
                    default:
                        if nalType == 5 {
                            containsIDR = true
                        }
                        var beLen = UInt32(nalLen).bigEndian
                        withUnsafeBytes(of: &beLen) { avcc.append(contentsOf: $0) }
                        avcc.append(base + nalStart, count: nalLen)
                    }
                }
                i = j
            }
        }

        return H264AnnexBResult(sps: sps, pps: pps, avccData: avcc, containsIDR: containsIDR)
    }
}
