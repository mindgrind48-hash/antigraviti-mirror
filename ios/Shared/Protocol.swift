import Foundation
import CryptoKit

// Swift implementation of screen-share protocol v1.2 (bit-for-bit compatible with protocol/include/ss/protocol.h).
enum MsgType: UInt8 {
    case hello = 0x01, helloAck = 0x02, auth = 0x03
    case videoConfig = 0x10, videoFrame = 0x11
    case audioConfig = 0x20, audioFrame = 0x21
    case ping = 0x30, pong = 0x31, stats = 0x40
    case requestKeyframe = 0x50, setQuality = 0x51, orientation = 0x52
    case bye = 0x7F

    static func isKnown(_ raw: UInt8) -> Bool {
        return MsgType(rawValue: raw) != nil
    }
}

enum VideoCodec: UInt8 { case h264 = 1, hevc = 2 }
enum AudioSource: UInt8 { case app = 0, mic = 1 }
enum AuthStage: UInt8 { case challenge = 0, response = 1, result = 2 }

enum VideoFlags {
    static let fullRange: UInt32 = 0x01
    static let matrixBT709: UInt32 = 0x00
    static let matrixBT601: UInt32 = 0x02
    static let matrixBT2020: UInt32 = 0x04
    static let rawOriShift: UInt32 = 3
}

enum QualityFlags {
    static let appAudio: UInt8 = 0x01
    static let micAudio: UInt8 = 0x02
    static let forceKey: UInt8 = 0x04
    static let fullRange: UInt8 = 0x08
    static let lowLatency: UInt8 = 0x10
    static let balanced: UInt8 = 0x20
    static let smooth: UInt8 = 0x40
}

enum HelloFlags {
    static let audioCap: UInt32 = 0x01
    static let usbTransport: UInt32 = 0x02
}

enum SSPorts {
    static let lanTcp: UInt16 = 5005
    static let udpBeacon: UInt16 = 5006
    static let usbTcp: UInt16 = 5007
    static let prefsTcp: UInt16 = 5009
}

struct ByteWriter {
    var data = Data()
    init(capacity: Int = 0) { if capacity > 0 { data.reserveCapacity(capacity) } }
    mutating func u8(_ v: UInt8) { data.append(v) }
    mutating func u16(_ v: UInt16) { u8(UInt8(v >> 8)); u8(UInt8(v & 0xFF)) }
    mutating func u32(_ v: UInt32) { u16(UInt16(v >> 16)); u16(UInt16(v & 0xFFFF)) }
    mutating func u64(_ v: UInt64) { u32(UInt32(v >> 32)); u32(UInt32(v & 0xFFFF_FFFF)) }
    mutating func bytes(_ d: Data) { if !d.isEmpty { data.append(d) } }
    mutating func bytes(_ p: UnsafeRawPointer, count: Int) {
        if count > 0 { data.append(contentsOf: UnsafeRawBufferPointer(start: p, count: count)) }
    }
}

struct ByteReader {
    let data: Data
    var o = 0
    var ok = true
    init(_ d: Data) { data = d }
    mutating func u8() -> UInt8 {
        guard o + 1 <= data.count else { ok = false; return 0 }
        let v = data[data.startIndex + o]; o += 1; return v
    }
    mutating func u16() -> UInt16 { let h = UInt16(u8()); return (h << 8) | UInt16(u8()) }
    mutating func u32() -> UInt32 { let h = UInt32(u16()); return (h << 16) | UInt32(u16()) }
    mutating func u64() -> UInt64 { let h = UInt64(u32()); return (h << 32) | UInt64(u32()) }
    mutating func take(_ n: Int) -> Data {
        guard n >= 0, o + n <= data.count else { ok = false; return Data() }
        let start = data.startIndex + o
        o += n
        return data[start ..< start + n]
    }
}

func encodeFrame(type: MsgType, seq: UInt32, flags: UInt32 = 0, payload: Data) -> Data {
    var w = ByteWriter(capacity: 16 + payload.count)
    w.u16(0x5353); w.u8(1); w.u8(type.rawValue)
    w.u32(UInt32(payload.count)); w.u32(seq); w.u32(flags)
    w.bytes(payload)
    return w.data
}

final class FrameParser {
    private var buf = Data()
    private var off = 0
    private(set) var failed = false

    func reset() { buf.removeAll(keepingCapacity: false); off = 0; failed = false }
    func feed(_ d: Data) {
        guard !failed, !d.isEmpty else { return }
        if off > 0 && off >= buf.count / 2 {
            buf = Data(buf[buf.startIndex + off ..< buf.endIndex])
            off = 0
        }
        buf.append(d)
    }
    func next() -> (type: UInt8, flags: UInt32, payload: Data)? {
        guard !failed else { return nil }
        let avail = buf.count - off
        guard avail >= 16 else { return nil }
        let s = buf.startIndex + off
        let magic = (UInt16(buf[s]) << 8) | UInt16(buf[s + 1])
        let ver = buf[s + 2]
        let typ = buf[s + 3]
        let len = (Int(buf[s + 4]) << 24) | (Int(buf[s + 5]) << 16) | (Int(buf[s + 6]) << 8) | Int(buf[s + 7])
        let flags = (UInt32(buf[s + 12]) << 24) | (UInt32(buf[s + 13]) << 16) | (UInt32(buf[s + 14]) << 8) | UInt32(buf[s + 15])
        if magic != 0x5353 || ver != 1 || !MsgType.isKnown(typ) || len < 0 || len > 16 * 1024 * 1024 {
            failed = true; return nil
        }
        guard avail >= 16 + len else { return nil }
        let pStart = s + 16
        let payload = len > 0 ? Data(buf[pStart ..< pStart + len]) : Data()
        off += 16 + len
        if off == buf.count { buf.removeAll(keepingCapacity: true); off = 0 }
        return (typ, flags, payload)
    }
}

func hmacSha256(key: String, message: Data) -> Data {
    let sk = SymmetricKey(data: Data(key.utf8))
    return Data(HMAC<SHA256>.authenticationCode(for: message, using: sk))
}

func nowNs() -> UInt64 { DispatchTime.now().uptimeNanoseconds }

enum SharedPrefs {
    static let manualIpKey = "manual_pc_ip"
    static let pinKey = "pairing_pin"
    static let codecKey = "pref_codec"       // 2=HEVC, 1=H264
    static let maxEdgeKey = "pref_max_edge"  // 0, 2560, 1920, 1280
    static let fpsKey = "pref_fps"           // 30, 60, 120
    static let latencyKey = "pref_latency"   // 0=UltraLow, 1=Balanced, 2=Smooth
    static let bitrateKey = "pref_bitrate"   // 5..100 Mbps
    static let colorKey = "pref_color"       // 0=Auto, 1=Full, 2=Limited
    static let rotModeKey = "pref_rot_mode"  // 0=Auto(Fixed), 1=InvLand, 2..5=0/90/180/270
    static let appAudioKey = "pref_app_audio"
    static let micAudioKey = "pref_mic_audio"
    static func store() -> UserDefaults { UserDefaults.standard }
}
