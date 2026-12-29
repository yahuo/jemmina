import CoreGraphics
import Foundation
import UIKit

enum SessionState: Equatable {
    case idle
    case connecting
    case connected
    case disconnected(error: String?)
}

enum HostKeyPrompt: Equatable, Identifiable {
    case unknown(host: String, port: UInt16, keyType: String, fingerprint: String)
    case mismatch(host: String, port: UInt16, keyType: String, expected: String, actual: String)

    var id: String {
        switch self {
        case .unknown(let host, let port, _, let fp):
            return "unknown:\(host):\(port):\(fp)"
        case .mismatch(let host, let port, _, _, let actual):
            return "mismatch:\(host):\(port):\(actual)"
        }
    }

    var isTLSCertificate: Bool {
        switch self {
        case .unknown(_, _, let keyType, _), .mismatch(_, _, let keyType, _, _):
            return keyType == "TLS"
        }
    }
}

struct CursorState {
    var image: CGImage?
    var hotspot: CGPoint
    var visible: Bool

    static let defaultArrow = CursorState(image: nil, hotspot: .zero, visible: true)
}

enum PointerInputMode: String, CaseIterable {
    case trackpad
    case directTouch
}

enum TouchPhase {
    case down
    case move
    case up
    case cancel
}

struct PointerButtons: OptionSet, Equatable {
    let rawValue: Int32
    static let left = PointerButtons(rawValue: 1 << 0)
    static let middle = PointerButtons(rawValue: 1 << 1)
    static let right = PointerButtons(rawValue: 1 << 2)
}

protocol RemoteSessionDelegate: AnyObject {
    func session(_ session: any RemoteSession, didChangeState state: SessionState)
    func session(_ session: any RemoteSession, didUpdateVideoSize size: CGSize)
    func session(_ session: any RemoteSession, didUpdateCursor cursor: CursorState)
    func session(_ session: any RemoteSession, didReceiveClipboardText text: String)
    func session(_ session: any RemoteSession, didReceiveClipboardImage pngData: Data)
    func session(_ session: any RemoteSession, didEncounterHostKey prompt: HostKeyPrompt)
}

protocol RemoteSession: AnyObject {
    var kind: ConnectionKind { get }
    var delegate: RemoteSessionDelegate? { get set }
    var videoPipeline: VideoDisplayPipeline { get }
    var isAudioMuted: Bool { get set }
    /// Whether the remote machine named a Unix as its system. Settled by the time `.connected` is reported.
    var remoteRunsLinux: Bool { get }

    func connect(viewportPixels: CGSize, scale: CGFloat, largestScreenSide: Int)
    func disconnect()

    func sendPointer(normalized: CGPoint, buttons: PointerButtons)
    /// `deltaX` / `deltaY`: positive = scroll right / scroll up in UI gesture space.
    /// Each protocol maps sign appropriately.
    func sendScroll(normalized: CGPoint, deltaX: Double, deltaY: Double, stopped: Bool)
    /// True while the remote takes real touch contacts (Windows over RDP, once the server has opened its
    /// multi-touch channel). Every other remote gets fingers as mouse input.
    var supportsNativeTouch: Bool { get }
    /// `id` is 1...10 and stays with one finger from `.down` until its `.up` or `.cancel`.
    func sendTouch(id: Int32, phase: TouchPhase, normalized: CGPoint)
    func sendKey(evdev: UInt32, down: Bool, shifted: Bool)
    func sendClipboardText(_ text: String)
    func sendClipboardImage(_ pngData: Data)
    func sendCtrlAltDel()
    func setRdpDisplayScale(_ scale: RdpDisplayScale)
    func updateViewport(pixels: CGSize, scale: CGFloat, largestScreenSide: Int)
    func releaseAllInputs()
}

extension RemoteSession {
    var isAudioMuted: Bool {
        get { false }
        set {}
    }

    var supportsNativeTouch: Bool { false }
    func sendTouch(id: Int32, phase: TouchPhase, normalized: CGPoint) {}
    func sendClipboardImage(_ pngData: Data) {}
    func sendCtrlAltDel() {}
    func setRdpDisplayScale(_ scale: RdpDisplayScale) {}
}

extension RemoteSession {
    var remoteRunsLinux: Bool { false }
}
