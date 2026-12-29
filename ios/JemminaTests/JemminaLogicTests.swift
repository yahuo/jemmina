import CoreGraphics
import CryptoKit
import GliffBridge
import UIKit
import XCTest
@testable import Jemmina

final class JemminaLogicTests: XCTestCase {
    // MARK: - Video Codec Utils

    func testParseLengthPrefixedParameterSets() {
        // VPS (3 bytes) + SPS (4 bytes) + PPS (2 bytes)
        let raw = Data([
            0x00, 0x00, 0x00, 0x03, 0x40, 0x01, 0x0C,
            0x00, 0x00, 0x00, 0x04, 0x42, 0x01, 0x01, 0x02,
            0x00, 0x00, 0x00, 0x02, 0x44, 0x01,
        ])
        let parsed = VideoCodecUtils.parseLengthPrefixedParameterSets(raw)
        XCTAssertEqual(parsed, [
            Data([0x40, 0x01, 0x0C]),
            Data([0x42, 0x01, 0x01, 0x02]),
            Data([0x44, 0x01]),
        ])
        // Truncated buffer must return nil
        XCTAssertNil(VideoCodecUtils.parseLengthPrefixedParameterSets(Data([0x00, 0x00, 0x00, 0x05, 0x40])))
        XCTAssertNil(VideoCodecUtils.parseLengthPrefixedParameterSets(Data([0x00, 0x00])))
    }

    func testConvertH264AnnexBToAVCCExtractsSPSPPSStripsAUD() {
        // 4-byte start code AUD (type 9) + 4-byte SPS (type 7) + 3-byte PPS (type 8) + 4-byte IDR (type 5)
        let annexB = Data([
            0x00, 0x00, 0x00, 0x01, 0x09, 0x10,
            0x00, 0x00, 0x00, 0x01, 0x67, 0x64, 0x00, 0x28,
            0x00, 0x00, 0x01, 0x68, 0xEE, 0x3C,
            0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x21, 0xA0,
        ])
        let res = VideoCodecUtils.convertH264AnnexBToAVCC(annexB)
        XCTAssertEqual(res.sps, [Data([0x67, 0x64, 0x00, 0x28])])
        XCTAssertEqual(res.pps, [Data([0x68, 0xEE, 0x3C])])
        XCTAssertTrue(res.containsIDR)
        // AVCC payload should only hold the 5-byte IDR NALU with 4-byte BE length prefix.
        XCTAssertEqual(res.avccData, Data([
            0x00, 0x00, 0x00, 0x05, 0x65, 0x88, 0x84, 0x21, 0xA0,
        ]))
    }

    func testConvertH264AnnexBNonIDRFrame() {
        let pFrame = Data([0x00, 0x00, 0x01, 0x41, 0x9A, 0x01])
        let res = VideoCodecUtils.convertH264AnnexBToAVCC(pFrame)
        XCTAssertTrue(res.sps.isEmpty)
        XCTAssertTrue(res.pps.isEmpty)
        XCTAssertFalse(res.containsIDR)
        XCTAssertEqual(res.avccData, Data([0x00, 0x00, 0x00, 0x03, 0x41, 0x9A, 0x01]))
    }

    // MARK: - KeyMap

    func testHIDToEvdevAndEvdevToMacKeycode() {
        XCTAssertEqual(KeyMap.hidUsageToEvdev(.keyboardA), KeyMap.evdevA)
        XCTAssertEqual(KeyMap.hidUsageToEvdev(.keyboardReturnOrEnter), KeyMap.evdevEnter)
        XCTAssertEqual(KeyMap.hidUsageToEvdev(.keyboardLeftGUI), KeyMap.evdevLeftMeta)
        XCTAssertEqual(KeyMap.hidUsageToEvdev(.keyboardEscape), KeyMap.evdevEsc)

        // Matches remmina-plugin-applehp/src/keymap.c
        XCTAssertEqual(KeyMap.evdevToMacKeycode(KeyMap.evdevA), 0x00)
        XCTAssertEqual(KeyMap.evdevToMacKeycode(KeyMap.evdevEnter), 0x24)
        XCTAssertEqual(KeyMap.evdevToMacKeycode(KeyMap.evdevEsc), 0x35)
        XCTAssertEqual(KeyMap.evdevToMacKeycode(KeyMap.evdevLeftMeta), 0x37)
        XCTAssertEqual(KeyMap.evdevToMacKeycode(KeyMap.evdevLeftAlt), 0x3A)
        XCTAssertEqual(KeyMap.evdevToMacKeycode(KeyMap.evdevLeftCtrl), 0x3B)
        XCTAssertEqual(KeyMap.evdevToMacKeycode(KeyMap.evdevLeft), 0x7B)
        XCTAssertEqual(KeyMap.evdevToMacKeycode(KeyMap.evdevUp), 0x7E)
    }

    func testUSASCIIStrokeMapping() {
        XCTAssertEqual(KeyMap.asciiToUSKeyStroke("a"), KeyMap.KeyStroke(evdev: KeyMap.evdevA, shift: false))
        XCTAssertEqual(KeyMap.asciiToUSKeyStroke("A"), KeyMap.KeyStroke(evdev: KeyMap.evdevA, shift: true))
        XCTAssertEqual(KeyMap.asciiToUSKeyStroke("@"), KeyMap.KeyStroke(evdev: KeyMap.evdev2, shift: true))
        XCTAssertEqual(KeyMap.asciiToUSKeyStroke("/"), KeyMap.KeyStroke(evdev: KeyMap.evdevSlash, shift: false))
        XCTAssertEqual(KeyMap.asciiToUSKeyStroke("?"), KeyMap.KeyStroke(evdev: KeyMap.evdevSlash, shift: true))
        XCTAssertEqual(KeyMap.asciiToUSKeyStroke("\n"), KeyMap.KeyStroke(evdev: KeyMap.evdevEnter, shift: false))
        // Non-ASCII must be dropped
        XCTAssertNil(KeyMap.asciiToUSKeyStroke("中"))
    }

    // MARK: - Coordinate Mapper & Display Sizing

    func testAppleHPCoordinateMapping() {
        let pt = CoordinateMapper.appleHPPoint(
            normalized: CGPoint(x: 0.5, y: 0.25),
            framebuffer: CGSize(width: 1440, height: 900)
        )
        XCTAssertEqual(pt.x, 720)
        XCTAssertEqual(pt.y, 225)

        let clamped = CoordinateMapper.appleHPPoint(
            normalized: CGPoint(x: 1.5, y: -0.2),
            framebuffer: CGSize(width: 1440, height: 900)
        )
        XCTAssertEqual(clamped.x, 1439)
        XCTAssertEqual(clamped.y, 0)
    }

    func testGliffLogicalCoordinateMapping() {
        let pt = CoordinateMapper.gliffPoint(
            normalized: CGPoint(x: 0.5, y: 0.5),
            streamWidth: 3840,
            streamHeight: 2160,
            scaleMilli: 2000
        )
        XCTAssertEqual(pt.x, 960.0, accuracy: 0.001)
        XCTAssertEqual(pt.y, 540.0, accuracy: 0.001)
    }

    func testAppleHPDisplayForRespectsBounds() {
        // Small iPhone portrait pixels -> grown to min 525x800 points at 2x
        let phone = CoordinateMapper.appleHPDisplayFor(
            pixels: CGSize(width: 750, height: 1334),
            scale: 2,
            largestScreenSide: 1334
        )
        XCTAssertEqual(phone.density, 2)
        XCTAssertGreaterThanOrEqual(phone.height, 800)
        XCTAssertGreaterThanOrEqual(phone.width, 525)

        // Large iPad Pro landscape pixels
        let ipad = CoordinateMapper.appleHPDisplayFor(
            pixels: CGSize(width: 2732, height: 2048),
            scale: 2,
            largestScreenSide: 2732
        )
        XCTAssertEqual(ipad.density, 2)
        XCTAssertEqual(ipad.width, 1366)
        XCTAssertEqual(ipad.height, 1024)
        XCTAssertEqual(ipad.maxSide, 2732)
    }

    func testClickCounterAccumulatesAndCapsAtThree() {
        var counter = ClickCounter()
        XCTAssertEqual(counter.registerPress(button: 1, x: 100, y: 100, now: 1.0), 1)
        XCTAssertEqual(counter.registerPress(button: 1, x: 103, y: 102, now: 1.2), 2)
        XCTAssertEqual(counter.registerPress(button: 1, x: 104, y: 102, now: 1.35), 3)
        XCTAssertEqual(counter.registerPress(button: 1, x: 104, y: 102, now: 1.5), 1)
        // Too far away resets to 1
        XCTAssertEqual(counter.registerPress(button: 1, x: 150, y: 102, now: 1.6), 1)
        // Too slow (>400ms) resets to 1
        XCTAssertEqual(counter.registerPress(button: 1, x: 150, y: 102, now: 2.2), 1)
    }

    // MARK: - Sticky Modifiers State Machine

    func testStickyModifierLifecycle() {
        var sm = StickyModifierStateMachine()
        XCTAssertEqual(sm.state(of: .superKey), .off)

        // Single tap -> oneShot (no immediate remote press so Super alone doesn't trigger launcher)
        let first = sm.tap(.superKey)
        XCTAssertEqual(first.newState, .oneShot)
        XCTAssertTrue(first.remoteTransitions.isEmpty)

        // Consumed by next key
        let consumed = sm.consumeOneShots()
        XCTAssertEqual(consumed, [KeyMap.evdevLeftMeta])
        XCTAssertEqual(sm.state(of: .superKey), .off)

        // Double tap -> oneShot then locked (sends remote down)
        _ = sm.tap(.ctrl)
        let locked = sm.tap(.ctrl)
        XCTAssertEqual(locked.newState, .locked)
        XCTAssertEqual(locked.remoteTransitions.count, 1)
        XCTAssertEqual(locked.remoteTransitions[0].evdev, KeyMap.evdevLeftCtrl)
        XCTAssertTrue(locked.remoteTransitions[0].down)

        // Next key does not consume locked modifier
        XCTAssertTrue(sm.consumeOneShots().isEmpty)
        XCTAssertEqual(sm.state(of: .ctrl), .locked)

        // Reset releases locked modifier
        let released = sm.resetAll()
        XCTAssertEqual(released, [KeyMap.evdevLeftCtrl])
        XCTAssertEqual(sm.state(of: .ctrl), .off)
    }

    // MARK: - Audio Ring Buffer

    func testAudioRingBufferGatheringPlaybackAndMute() {
        let ring = AudioRingBuffer(sampleRate: 48_000)
        // Low water at 48kHz is 1440 frames (30ms). Below low water while gathering -> silence.
        let smallCount = 480
        var smallInput = [Float](repeating: 0, count: smallCount * 2)
        for i in 0..<smallCount {
            smallInput[i * 2] = 0.25
            smallInput[i * 2 + 1] = -0.25
        }
        smallInput.withUnsafeBufferPointer { buf in
            ring.writeInterleavedStereo(buf.baseAddress!, frameCount: smallCount)
        }
        var outL = [Float](repeating: 1, count: smallCount)
        var outR = [Float](repeating: 1, count: smallCount)
        ring.readNonInterleaved(left: &outL, right: &outR, frameCount: smallCount)
        XCTAssertEqual(outL[0], 0)
        XCTAssertEqual(outR[0], 0)
        XCTAssertEqual(ring.availableFrames, smallCount)

        // Write enough to cross lowWaterFrames (1440)
        let batch = 1200
        var stereo = [Float](repeating: 0, count: batch * 2)
        for i in 0..<batch {
            stereo[i * 2] = Float(i + 1)
            stereo[i * 2 + 1] = Float(-(i + 1))
        }
        stereo.withUnsafeBufferPointer { buf in
            ring.writeInterleavedStereo(buf.baseAddress!, frameCount: batch)
        }
        XCTAssertEqual(ring.availableFrames, smallCount + batch)

        // Read first 480 frames -> gets the 0.25 / -0.25 samples
        ring.readNonInterleaved(left: &outL, right: &outR, frameCount: smallCount)
        XCTAssertEqual(outL[0], 0.25, accuracy: 1e-6)
        XCTAssertEqual(outR[0], -0.25, accuracy: 1e-6)

        // Mute drains ring while outputting silence
        ring.isMuted = true
        var mutedL = [Float](repeating: 1, count: 200)
        var mutedR = [Float](repeating: 1, count: 200)
        ring.readNonInterleaved(left: &mutedL, right: &mutedR, frameCount: 200)
        XCTAssertEqual(mutedL[0], 0)
        XCTAssertEqual(mutedR[0], 0)
        XCTAssertEqual(ring.availableFrames, batch - 200)
    }

    func testAudioRingBufferTrimsExcessLatency() {
        let ring = AudioRingBuffer(sampleRate: 48_000)
        // High water is 3840 frames (80ms), low water is 1440 frames (30ms).
        let total = 5000
        var input = [Float](repeating: 0, count: total * 2)
        for i in 0..<total {
            input[i * 2] = Float(i)
            input[i * 2 + 1] = Float(i)
        }
        input.withUnsafeBufferPointer { buf in
            ring.writeInterleavedStereo(buf.baseAddress!, frameCount: total)
        }
        var outL = [Float](repeating: 0, count: 240)
        var outR = [Float](repeating: 0, count: 240)
        ring.readNonInterleaved(left: &outL, right: &outR, frameCount: 240)
        // Should have trimmed 5000 -> 1440 (skipping first 3560 frames), then read 240 frames.
        XCTAssertEqual(outL[0], 3560, accuracy: 1e-5)
        XCTAssertEqual(ring.availableFrames, ring.lowWaterFrames - 240)
    }

    // MARK: - Direct Touch Bounds & Clipboard PNG Limit

    func testNormalizedPointIfInsideRejectsLetterboxMargins() {
        let videoRect = CGRect(x: 0, y: 100, width: 400, height: 200)
        // Top & bottom black bars return nil
        XCTAssertNil(CoordinateMapper.normalizedPointIfInside(CGPoint(x: 200, y: 50), in: videoRect))
        XCTAssertNil(CoordinateMapper.normalizedPointIfInside(CGPoint(x: 200, y: 310), in: videoRect))
        // Inside video rect maps accurately
        let mid = CoordinateMapper.normalizedPointIfInside(CGPoint(x: 200, y: 200), in: videoRect)
        XCTAssertNotNil(mid)
        XCTAssertEqual(mid!.x, 0.5, accuracy: 1e-6)
        XCTAssertEqual(mid!.y, 0.5, accuracy: 1e-6)
    }

    func testPrepareClipboardPNGDownscalesWhenOverLimit() {
        let format = UIGraphicsImageRendererFormat()
        format.scale = 1
        let size = CGSize(width: 400, height: 400)
        let image = UIGraphicsImageRenderer(size: size, format: format).image { ctx in
            // Draw varied stripes so PNG compresses to a nontrivial size
            for y in stride(from: 0, to: 400, by: 4) {
                UIColor(
                    red: CGFloat((y * 13) % 255) / 255.0,
                    green: CGFloat((y * 29) % 255) / 255.0,
                    blue: CGFloat((y * 53) % 255) / 255.0,
                    alpha: 1
                ).setFill()
                ctx.fill(CGRect(x: 0, y: y, width: 400, height: 4))
            }
        }
        let fullPNG = image.pngData()!
        // Under cap returns exact raw bytes
        let passthrough = SessionController.prepareClipboardPNG(rawPNG: fullPNG, image: image, maxBytes: fullPNG.count + 1024)
        XCTAssertEqual(passthrough, fullPNG)

        // Tighter cap forces downscale below cap
        let tightCap = max(512, fullPNG.count / 2)
        let downscaled = SessionController.prepareClipboardPNG(rawPNG: fullPNG, image: image, maxBytes: tightCap)
        XCTAssertNotNil(downscaled)
        XCTAssertLessThanOrEqual(downscaled!.count, tightCap)

        // Impossible cap returns nil cleanly
        XCTAssertNil(SessionController.prepareClipboardPNG(rawPNG: fullPNG, image: image, maxBytes: 10))
    }

    // MARK: - Review Fixes Regression Tests

    func testParseH264ExtradataSupportsAnnexBAndAVCC() {
        let sps = Data([0x67, 0x64, 0x00, 0x28, 0xAC])
        let pps = Data([0x68, 0xEE, 0x3C, 0x80])

        // Annex B extradata
        var annexB = Data([0x00, 0x00, 0x00, 0x01])
        annexB.append(sps)
        annexB.append(contentsOf: [0x00, 0x00, 0x01])
        annexB.append(pps)
        let parsedAnnexB = VideoCodecUtils.parseH264Extradata(annexB)
        XCTAssertEqual(parsedAnnexB?.sps, [sps])
        XCTAssertEqual(parsedAnnexB?.pps, [pps])

        // AVCDecoderConfigurationRecord (avcC)
        var avcC = Data([
            0x01, 0x64, 0x00, 0x28, 0xFF, 0xE1,
            0x00, UInt8(sps.count),
        ])
        avcC.append(sps)
        avcC.append(contentsOf: [0x01, 0x00, UInt8(pps.count)])
        avcC.append(pps)
        let parsedAVCC = VideoCodecUtils.parseH264Extradata(avcC)
        XCTAssertEqual(parsedAVCC?.sps, [sps])
        XCTAssertEqual(parsedAVCC?.pps, [pps])

        // Malformed / truncated returns nil
        XCTAssertNil(VideoCodecUtils.parseH264Extradata(Data([0x01, 0x64, 0x00])))
        XCTAssertNil(VideoCodecUtils.parseH264Extradata(Data()))
    }

    func testConnectionPortParsingAndEffectivePortBounds() {
        XCTAssertEqual(Connection.parsePortInput(""), 0)
        XCTAssertEqual(Connection.parsePortInput("   "), 0)
        XCTAssertEqual(Connection.parsePortInput("1"), 1)
        XCTAssertEqual(Connection.parsePortInput("5900"), 5900)
        XCTAssertEqual(Connection.parsePortInput("65535"), 65535)

        XCTAssertNil(Connection.parsePortInput("0"))
        XCTAssertNil(Connection.parsePortInput("-1"))
        XCTAssertNil(Connection.parsePortInput("65536"))
        XCTAssertNil(Connection.parsePortInput("999999999999"))
        XCTAssertNil(Connection.parsePortInput("abc"))

        let badPortMac = Connection(name: "Mac", kind: .mac, host: "mac.local", port: 999999, username: "u")
        XCTAssertEqual(badPortMac.effectivePort, 5900)
        let badPortOmarchy = Connection(name: "Box", kind: .omarchy, host: "box.local", port: -5, username: "u")
        XCTAssertEqual(badPortOmarchy.effectivePort, 22)
    }

    func testValidatePrivateKeyPEMAcceptsValidAndRejectsInvalid() throws {
        // 1. Real OpenSSH Ed25519 key generated by GliffBridge
        var privBuf = [CChar](repeating: 0, count: 4096)
        var pubBuf = [CChar](repeating: 0, count: 1024)
        var errBuf = [CChar](repeating: 0, count: 256)
        let rc = "test".withCString { cComment in
            gliff_generate_ed25519_key(cComment, &privBuf, Int32(privBuf.count), &pubBuf, Int32(pubBuf.count), &errBuf, Int32(errBuf.count))
        }
        XCTAssertEqual(rc, 0)
        let realOpenSSH = String(cString: privBuf)
        XCTAssertNoThrow(try ConnectionStore.validatePrivateKeyPEM(realOpenSSH))

        // 2. Real P-256 PKCS#8 key generated by CryptoKit
        let realP256PEM = P256.Signing.PrivateKey().pemRepresentation
        XCTAssertNoThrow(try ConnectionStore.validatePrivateKeyPEM(realP256PEM))

        // 3. Real Ed25519 RFC 8410 PKCS#8 key
        let edSeed = Curve25519.Signing.PrivateKey().rawRepresentation
        var edPKCS8 = Data([0x30, 0x2E, 0x02, 0x01, 0x00, 0x30, 0x05, 0x06, 0x03, 0x2B, 0x65, 0x70, 0x04, 0x22, 0x04, 0x20])
        edPKCS8.append(edSeed)
        let realEdPKCS8PEM = """
        -----BEGIN PRIVATE KEY-----
        \(edPKCS8.base64EncodedString())
        -----END PRIVATE KEY-----
        """
        XCTAssertNoThrow(try ConnectionStore.validatePrivateKeyPEM(realEdPKCS8PEM))

        // Corrupted PKCS#8 payload (0x30 0x2E + garbage) MUST be rejected
        var fakePKCS8 = Data([0x30, 0x2E])
        fakePKCS8.append(Data(repeating: 0x11, count: 46))
        let fakePKCS8PEM = """
        -----BEGIN PRIVATE KEY-----
        \(fakePKCS8.base64EncodedString())
        -----END PRIVATE KEY-----
        """
        XCTAssertThrowsError(try ConnectionStore.validatePrivateKeyPEM(fakePKCS8PEM))

        // Corrupted OpenSSH key (valid header + magic, garbage body) MUST be rejected
        var fakeOpenSSH = Data("openssh-key-v1\0".utf8)
        fakeOpenSSH.append(Data(repeating: 0x42, count: 48))
        let fakeOpenSSHPEM = """
        -----BEGIN OPENSSH PRIVATE KEY-----
        \(fakeOpenSSH.base64EncodedString())
        -----END OPENSSH PRIVATE KEY-----
        """
        XCTAssertThrowsError(try ConnectionStore.validatePrivateKeyPEM(fakeOpenSSHPEM))

        // Public key line must be rejected
        XCTAssertThrowsError(try ConnectionStore.validatePrivateKeyPEM("ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAITest user@host"))

        // PEM public key (real SPKI and mislabeled PEM) must be rejected
        XCTAssertThrowsError(try ConnectionStore.validatePrivateKeyPEM(P256.Signing.PrivateKey().publicKey.pemRepresentation))
        let pemPublic = """
        -----BEGIN PUBLIC KEY-----
        \(edPKCS8.base64EncodedString())
        -----END PUBLIC KEY-----
        """
        XCTAssertThrowsError(try ConnectionStore.validatePrivateKeyPEM(pemPublic))

        // Truncated PEM (missing footer) must be rejected
        let truncated = realOpenSSH.replacingOccurrences(of: "-----END OPENSSH PRIVATE KEY-----", with: "")
        XCTAssertThrowsError(try ConnectionStore.validatePrivateKeyPEM(truncated))
    }

    func testConnectionStoreSaveFailsWhenPersistencePathUnwritable() throws {
        let blockerFile = FileManager.default.temporaryDirectory
            .appendingPathComponent("jemmina-blocker-\(UUID().uuidString)")
        try Data("not-a-directory".utf8).write(to: blockerFile)
        defer { try? FileManager.default.removeItem(at: blockerFile) }

        let store = ConnectionStore(directory: blockerFile)
        let conn = Connection(name: "Test", kind: .mac, host: "mac.local", port: 5900, username: "alice")
        XCTAssertThrowsError(try store.save(conn, password: "secret", privateKeyPEM: nil, passphrase: nil))
        XCTAssertTrue(store.connections.isEmpty)
        XCTAssertEqual(store.password(for: conn), "")
    }

    func testConnectionStoreCopyOnWriteRotatesCredentialRevision() throws {
        let tempDir = FileManager.default.temporaryDirectory
            .appendingPathComponent("jemmina-cow-\(UUID().uuidString)", isDirectory: true)
        defer { try? FileManager.default.removeItem(at: tempDir) }

        let store = ConnectionStore(directory: tempDir)
        let conn = Connection(name: "Mac", kind: .mac, host: "old.local", port: 5900, username: "alice")
        try store.save(conn, password: "old-password", privateKeyPEM: "", passphrase: "")
        defer {
            if let saved = store.connection(for: conn.id) {
                store.delete(saved)
            }
        }
        let firstRev = try XCTUnwrap(store.connection(for: conn.id)?.credentialRevision)
        XCTAssertEqual(store.password(for: store.connection(for: conn.id)!), "old-password")

        // Update host and password together -> revision rotates and old slot is removed.
        var updated = try XCTUnwrap(store.connection(for: conn.id))
        updated.host = "new.local"
        try store.save(updated, password: "new-password", privateKeyPEM: nil, passphrase: nil)
        let reloaded = ConnectionStore(directory: tempDir)
        let persisted = try XCTUnwrap(reloaded.connection(for: conn.id))
        XCTAssertEqual(persisted.host, "new.local")
        XCTAssertNotEqual(persisted.credentialRevision, firstRev)
        XCTAssertEqual(reloaded.password(for: persisted), "new-password")
        // Old Keychain revision slot must have been cleaned up.
        let stale = try KeychainStore.loadData(account: KeychainStore.credentialsAccount(for: conn.id, revision: firstRev))
        XCTAssertNil(stale)
    }

    func testStickyModifierIsLockedMatchesEvdev() {
        var sm = StickyModifierStateMachine()
        XCTAssertFalse(sm.isLocked(evdev: KeyMap.evdevLeftCtrl))
        _ = sm.tap(.ctrl) // oneShot
        XCTAssertFalse(sm.isLocked(evdev: KeyMap.evdevLeftCtrl))
        _ = sm.tap(.ctrl) // locked
        XCTAssertTrue(sm.isLocked(evdev: KeyMap.evdevLeftCtrl))
        XCTAssertFalse(sm.isLocked(evdev: KeyMap.evdevRightCtrl))
        _ = sm.tap(.ctrl) // off
        XCTAssertFalse(sm.isLocked(evdev: KeyMap.evdevLeftCtrl))
    }

    // MARK: - Reusable Saved Credentials

    func testSavedCredentialReuseUpdateCoWAndDetachOnDelete() throws {
        let tempDir = FileManager.default.temporaryDirectory
            .appendingPathComponent("jemmina-creds-\(UUID().uuidString)", isDirectory: true)
        defer { try? FileManager.default.removeItem(at: tempDir) }

        let store = ConnectionStore(directory: tempDir)

        // Generate a real OpenSSH Ed25519 key pair via ConnectionStore helper
        let generatedPair = try ConnectionStore.generateEd25519KeyPair(comment: "cred-test")
        let realOpenSSH = generatedPair.privateKeyPEM
        XCTAssertTrue(generatedPair.publicKeyLine.hasPrefix("ssh-ed25519 "))

        // 1. Create reusable credential with generated public key line
        let cred = SavedCredential(name: "Personal", username: "jinxin", sshPublicKey: generatedPair.publicKeyLine)
        try store.saveCredential(cred, password: "pw1", privateKeyPEM: realOpenSSH, passphrase: "")
        defer {
            if let current = store.credential(for: cred.id) {
                try? store.deleteCredential(current)
            }
        }
        let savedCred = try XCTUnwrap(store.credential(for: cred.id))
        let rev1 = try XCTUnwrap(savedCred.secretRevision)
        XCTAssertTrue(store.hasSavedPrivateKey(for: savedCred))

        // 2. Attach two connections (Mac & Omarchy) to the same saved credential
        var macConn = Connection(name: "MACMAX", kind: .mac, host: "macmax.local", port: 5900, username: "jinxin", credentialID: savedCred.id)
        var omarchyConn = Connection(name: "Omarchy", kind: .omarchy, host: "omarchy.local", port: 22, username: "jinxin", credentialID: savedCred.id)
        try store.save(macConn, password: nil, privateKeyPEM: nil, passphrase: nil)
        try store.save(omarchyConn, password: nil, privateKeyPEM: nil, passphrase: nil)
        macConn = try XCTUnwrap(store.connection(for: macConn.id))
        omarchyConn = try XCTUnwrap(store.connection(for: omarchyConn.id))

        XCTAssertEqual(store.connectionsUsing(savedCred.id).count, 2)
        XCTAssertEqual(store.resolvedUsername(for: macConn), "jinxin")
        XCTAssertEqual(store.password(for: macConn), "pw1")
        XCTAssertEqual(store.privateKeyPEM(for: omarchyConn), realOpenSSH)

        // 3. Invalid private key update must fail without overwriting existing valid secrets,
        // and clearing password while referenced by a Mac connection must be rejected.
        XCTAssertThrowsError(
            try store.saveCredential(savedCred, password: "pw-bad", privateKeyPEM: "ssh-ed25519 AAAA not-a-private-key", passphrase: "")
        )
        XCTAssertThrowsError(
            try store.saveCredential(savedCred, password: "", privateKeyPEM: nil, passphrase: nil)
        )
        XCTAssertEqual(store.password(for: macConn), "pw1")
        XCTAssertEqual(store.privateKeyPEM(for: omarchyConn), realOpenSSH)

        // 4. Empty credential (neither password nor SSH key) must be rejected; clearing privateKeyPEM
        // while keeping password clears stored passphrase and sshPublicKey.
        let emptyCred = SavedCredential(name: "Empty", username: "dev")
        XCTAssertThrowsError(try store.saveCredential(emptyCred, password: "", privateKeyPEM: "", passphrase: ""))

        let keyAndPassCred = SavedCredential(name: "KeyAndPass", username: "dev", sshPublicKey: generatedPair.publicKeyLine)
        try store.saveCredential(keyAndPassCred, password: "pw", privateKeyPEM: realOpenSSH, passphrase: "unused-pass")
        defer {
            if let current = store.credential(for: keyAndPassCred.id) {
                try? store.deleteCredential(current)
            }
        }
        let savedKeyAndPass = try XCTUnwrap(store.credential(for: keyAndPassCred.id))
        XCTAssertTrue(store.hasSavedPassword(for: savedKeyAndPass))
        XCTAssertTrue(store.hasSavedPrivateKey(for: savedKeyAndPass))
        XCTAssertEqual(savedKeyAndPass.sshPublicKey, generatedPair.publicKeyLine)
        // Clearing privateKeyPEM while keeping password clears passphrase and sshPublicKey
        try store.saveCredential(savedKeyAndPass, password: nil, privateKeyPEM: "", passphrase: nil)
        let clearedKeyAndPass = try XCTUnwrap(store.credential(for: keyAndPassCred.id))
        let clearedSecrets = try store.loadSavedCredentialSecrets(for: clearedKeyAndPass)
        XCTAssertEqual(clearedSecrets.password, "pw")
        XCTAssertEqual(clearedSecrets.privateKeyPEM, "")
        XCTAssertEqual(clearedSecrets.passphrase, "")
        XCTAssertNil(clearedKeyAndPass.sshPublicKey)
        // Legacy useDefaultSSHKey=true connection bound to password-only saved credential must not fall back to default key
        let legacyBoundOmarchy = Connection(
            name: "LegacyOmarchy",
            kind: .omarchy,
            host: "omarchy.local",
            port: 22,
            username: "dev",
            credentialID: clearedKeyAndPass.id,
            useDefaultSSHKey: true
        )
        XCTAssertEqual(store.privateKeyPEM(for: legacyBoundOmarchy), "")
        XCTAssertEqual(store.passphrase(for: legacyBoundOmarchy), "")
        // Clearing the last remaining auth factor (password) must fail
        XCTAssertThrowsError(try store.saveCredential(clearedKeyAndPass, password: "", privateKeyPEM: nil, passphrase: nil))

        // 5. Updating saved credential propagates to all referencing connections and rotates CoW Keychain slot
        var editedCred = savedCred
        editedCred.username = "jinxin-new"
        try store.saveCredential(editedCred, password: "pw2", privateKeyPEM: nil, passphrase: nil)

        let reloaded = ConnectionStore(directory: tempDir)
        let reloadedCred = try XCTUnwrap(reloaded.credential(for: cred.id))
        let reloadedMac = try XCTUnwrap(reloaded.connection(for: macConn.id))
        let reloadedOmarchy = try XCTUnwrap(reloaded.connection(for: omarchyConn.id))
        XCTAssertNotEqual(reloadedCred.secretRevision, rev1)
        XCTAssertEqual(reloaded.resolvedUsername(for: reloadedMac), "jinxin-new")
        XCTAssertEqual(reloaded.password(for: reloadedMac), "pw2")
        XCTAssertEqual(reloaded.resolvedUsername(for: reloadedOmarchy), "jinxin-new")
        XCTAssertEqual(reloaded.privateKeyPEM(for: reloadedOmarchy), realOpenSSH)
        // Old revision Keychain slot must be cleaned up
        let staleSecret = try KeychainStore.loadData(account: KeychainStore.savedCredentialAccount(for: cred.id, revision: rev1))
        XCTAssertNil(staleSecret)

        // 5. Deleting credential detaches references, preserves latest username, and deletes Keychain secret
        let rev2 = try XCTUnwrap(reloadedCred.secretRevision)
        try reloaded.deleteCredential(reloadedCred)
        XCTAssertNil(reloaded.credential(for: cred.id))
        let detachedMac = try XCTUnwrap(reloaded.connection(for: macConn.id))
        XCTAssertNil(detachedMac.credentialID)
        XCTAssertEqual(detachedMac.username, "jinxin-new")
        XCTAssertEqual(reloaded.password(for: detachedMac), "")
        let deletedSecret = try KeychainStore.loadData(account: KeychainStore.savedCredentialAccount(for: cred.id, revision: rev2))
        XCTAssertNil(deletedSecret)
    }
}
