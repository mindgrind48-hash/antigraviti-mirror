import ReplayKit
import VideoToolbox
import Network
import CoreMedia
import AVFoundation
import UIKit

/// Broadcast Upload Extension v1.0 (tuned for iPhone 17 Pro Max + RTX 5070 + OBS).
/// Transports:
///   - Wired USB-C: NWListener on TCP 5007 (Windows Receiver connects via Apple usbmuxd — zero Wi-Fi needed!)
///   - Wi-Fi / LAN: Bonjour (_screenshare._tcp) + UDP beacon (5006) + optional manual IP
/// Automatically prefers USB-C when plugged in. Strict memory discipline (<50 MB jetsam cap).
class SampleHandler: RPBroadcastSampleHandler {
    private let q = DispatchQueue(label: "ss.net", qos: .userInteractive)
    private var browser: NWBrowser?
    private var udpListener: NWListener?
    private var usbListener: NWListener?
    private var conn: NWConnection?
    private var connIsUsb = false
    private var authed = false
    private var acked = false
    private var isFinishing = false

    // Negotiated / live-controlled settings (controlled from Windows Receiver SetQuality!)
    private var useHEVC = true
    private var targetBitrate = 25_000_000
    private var targetMaxEdge = 0          // 0 = native
    private var targetFps = 60
    private var enableAppAudio = true
    private var enableMicAudio = false
    private var forceFullRange = false

    private var seqs = [UInt8: UInt32]()
    private let parser = FrameParser()
    private var reconnectWork: DispatchWorkItem?
    private var statsTimer: DispatchSourceTimer?

    private let lock = NSLock()
    private var pending = 0
    private var forceKey = true
    private var droppedCount: UInt32 = 0
    private var encodeUsSum: UInt64 = 0
    private var encodeUsCount: UInt64 = 0

    // VideoToolbox encoder & scaler
    private var session: VTCompressionSession?
    private var transfer: VTPixelTransferSession?
    private var scalePool: CVPixelBufferPool?
    private var poolW = 0, poolH = 0
    private var encW = 0, encH = 0
    private var encCodecHEVC = true
    private var rotation: UInt8 = 0
    private var sentRotation: UInt8 = 255
    private var paramSets = Data()
    private var cachedNalLen: Int32 = 4
    private var configSent = false
    private var lastColorFlags: UInt32 = VideoFlags.matrixBT709
    private var audioConfigSent = [UInt8: Bool]()

    // MARK: - Lifecycle
    override func broadcastStarted(withSetupInfo setupInfo: [String: NSObject]?) {
        UIDevice.current.isBatteryMonitoringEnabled = true
        q.async { [weak self] in
            self?.startUsbListener()
            self?.startLanDiscovery()
            self?.startStatsTimer()
            self?.scheduleConnectTimeout()
        }
    }

    override func broadcastFinished() {
        isFinishing = true
        reconnectWork?.cancel()
        statsTimer?.cancel()
        sendSync(.bye, payload: { var w = ByteWriter(); w.u16(0); return w.data }())
        q.sync {
            self.conn?.cancel(); self.conn = nil
            self.browser?.cancel(); self.browser = nil
            self.udpListener?.cancel(); self.udpListener = nil
            self.usbListener?.cancel(); self.usbListener = nil
        }
        invalidateEncoder()
    }

    private func invalidateEncoder() {
        lock.lock()
        if let s = session { VTCompressionSessionInvalidate(s); session = nil }
        if let t = transfer { VTPixelTransferSessionInvalidate(t); transfer = nil }
        scalePool = nil
        poolW = 0; poolH = 0
        encW = 0; encH = 0
        configSent = false
        lock.unlock()
    }

    // MARK: - Transports (USB-C preferred + Bonjour + UDP Beacon)
    private func startUsbListener() {
        let tcp = NWProtocolTCP.Options()
        tcp.noDelay = true
        let params = NWParameters(tls: nil, tcp: tcp)
        params.allowLocalEndpointReuse = true
        guard let port = NWEndpoint.Port(rawValue: SSPorts.usbTcp),
              let listener = try? NWListener(using: params, on: port) else { return }
        listener.newConnectionHandler = { [weak self] incoming in
            guard let self = self else { incoming.cancel(); return }
            // Prefer USB-C incoming connection: replace any LAN connection cleanly!
            self.adoptConnection(incoming, isUsb: true)
        }
        listener.start(queue: q)
        usbListener = listener
    }

    private func startLanDiscovery() {
        // 1) Bonjour (_screenshare._tcp)
        browser?.cancel()
        let b = NWBrowser(for: .bonjour(type: "_screenshare._tcp", domain: nil), using: .tcp)
        b.browseResultsChangedHandler = { [weak self] results, _ in
            guard let self = self, self.conn == nil, let r = results.first else { return }
            self.dialLan(endpoint: r.endpoint)
        }
        b.start(queue: q)
        browser = b

        // 2) UDP Beacon listener (port 5006 — works even when mDNS/Bonjour is blocked by router)
        udpListener?.cancel()
        let udpParams = NWParameters.udp
        udpParams.allowLocalEndpointReuse = true
        if let port = NWEndpoint.Port(rawValue: SSPorts.udpBeacon),
           let u = try? NWListener(using: udpParams, on: port) {
            u.newConnectionHandler = { [weak self] uc in
                uc.start(queue: self?.q ?? .main)
                uc.receiveMessage { [weak self] data, _, _, _ in
                    guard let self = self, self.conn == nil,
                          let data = data, let text = String(data: data, encoding: .utf8),
                          text.hasPrefix("SSBEACON1|") else { uc.cancel(); return }
                    let parts = text.split(separator: "|")
                    if parts.count >= 2, let tcpPort = UInt16(parts[1]),
                       case let .hostPort(host, _) = uc.endpoint,
                       let nwPort = NWEndpoint.Port(rawValue: tcpPort) {
                        self.dialLan(endpoint: .hostPort(host: host, port: nwPort))
                    }
                    uc.cancel()
                }
            }
            u.start(queue: q)
            udpListener = u
        }

        // 3) Optional saved manual PC IP
        if let savedIp = SharedPrefs.store().string(forKey: SharedPrefs.manualIpKey),
           !savedIp.trimmingCharacters(in: .whitespaces).isEmpty,
           let nwPort = NWEndpoint.Port(rawValue: SSPorts.lanTcp) {
            let ip = savedIp.trimmingCharacters(in: .whitespaces)
            q.asyncAfter(deadline: .now() + 1.0) { [weak self] in
                guard let self = self, self.conn == nil else { return }
                self.dialLan(endpoint: .hostPort(host: NWEndpoint.Host(ip), port: nwPort))
            }
        }
    }

    private func dialLan(endpoint: NWEndpoint) {
        guard conn == nil, !isFinishing else { return }
        let tcp = NWProtocolTCP.Options()
        tcp.noDelay = true
        let c = NWConnection(to: endpoint, using: NWParameters(tls: nil, tcp: tcp))
        adoptConnection(c, isUsb: false)
    }

    private func adoptConnection(_ c: NWConnection, isUsb: Bool) {
        if let existing = conn {
            if connIsUsb && !isUsb {
                // Already on USB-C: ignore new LAN connection
                c.cancel()
                return
            }
            existing.cancel()
        }
        reconnectWork?.cancel()
        conn = c
        connIsUsb = isUsb
        authed = false
        acked = false
        parser.reset()
        seqs.removeAll()
        audioConfigSent.removeAll()
        lock.lock()
        pending = 0
        configSent = false
        forceKey = true
        lock.unlock()

        c.stateUpdateHandler = { [weak self] st in
            guard let self = self, self.conn === c else { return }
            switch st {
            case .ready:
                self.sendHello()
                self.receiveLoop(for: c)
            case .failed, .cancelled:
                self.handleDisconnect(c)
            default: break
            }
        }
        c.start(queue: q)
    }

    private func handleDisconnect(_ c: NWConnection) {
        guard conn === c else { return }
        conn = nil
        connIsUsb = false
        acked = false
        authed = false
        lock.lock(); pending = 0; configSent = false; forceKey = true; lock.unlock()
        guard !isFinishing else { return }
        // Retry LAN discovery while USB listener stays active (keep broadcast alive 30 s)
        startLanDiscovery()
        scheduleConnectTimeout(seconds: 30)
    }

    private func scheduleConnectTimeout(seconds: Double = 20) {
        reconnectWork?.cancel()
        let item = DispatchWorkItem { [weak self] in
            guard let self = self, self.conn == nil, !self.isFinishing else { return }
            self.finishBroadcastWithError(NSError(
                domain: "ScreenShare", code: 1,
                userInfo: [NSLocalizedDescriptionKey:
                    "No PC found. Open ScreenShare Receiver on Windows 11 (USB-C with Apple Devices, or same Wi-Fi network)."]))
        }
        reconnectWork = item
        q.asyncAfter(deadline: .now() + seconds, execute: item)
    }

    // MARK: - Messaging
    private func sendHello() {
        var w = ByteWriter()
        w.u8(0)            // sender (phone)
        w.u16(1); w.u16(1) // proto min/max
        w.u8(3)            // H.264 + HEVC capable
        let bounds = UIScreen.main.nativeBounds
        w.u16(UInt16(clamping: Int(bounds.width)))
        w.u16(UInt16(clamping: Int(bounds.height)))
        w.u8(60)
        let name = Array(UIDevice.current.name.utf8.prefix(255))
        w.u8(UInt8(name.count))
        w.bytes(Data(name))
        var flags = HelloFlags.audioCap
        if connIsUsb { flags |= HelloFlags.usbTransport }
        send(.hello, flags: flags, payload: w.data)
    }

    private func send(_ t: MsgType, flags: UInt32 = 0, payload: Data, counted: Bool = false) {
        q.async { [weak self] in
            guard let self = self else { return }
            guard let c = self.conn else {
                if counted { self.lock.lock(); self.pending = max(0, self.pending - 1); self.lock.unlock() }
                return
            }
            let s = self.seqs[t.rawValue] ?? 0
            self.seqs[t.rawValue] = s &+ 1
            let d = encodeFrame(type: t, seq: s, flags: flags, payload: payload)
            c.send(content: d, completion: .contentProcessed { [weak self] _ in
                if counted, let self = self {
                    self.lock.lock()
                    self.pending = max(0, self.pending - 1)
                    self.lock.unlock()
                }
            })
        }
    }

    private func sendSync(_ t: MsgType, payload: Data) {
        let sem = DispatchSemaphore(value: 0)
        q.async { [weak self] in
            guard let self = self, let c = self.conn else { sem.signal(); return }
            let s = self.seqs[t.rawValue] ?? 0
            self.seqs[t.rawValue] = s &+ 1
            let d = encodeFrame(type: t, seq: s, payload: payload)
            c.send(content: d, completion: .contentProcessed { _ in sem.signal() })
        }
        _ = sem.wait(timeout: .now() + 0.25)
    }

    private func receiveLoop(for c: NWConnection) {
        c.receive(minimumIncompleteLength: 1, maximumLength: 65536) { [weak self] data, _, done, err in
            guard let self = self, self.conn === c else { return }
            if let d = data, !d.isEmpty {
                self.parser.feed(d)
                while let m = self.parser.next() {
                    self.handle(type: m.type, flags: m.flags, payload: m.payload)
                }
                if self.parser.failed { c.cancel(); return }
            }
            if done || err != nil { self.handleDisconnect(c); return }
            self.receiveLoop(for: c)
        }
    }

    private func handle(type: UInt8, flags: UInt32, payload: Data) {
        switch type {
        case MsgType.auth.rawValue:
            var r = ByteReader(payload)
            let stage = r.u8(); let code = r.u8(); let n = Int(r.u16()); let nonce = r.take(n)
            guard r.ok else { return }
            if stage == AuthStage.challenge.rawValue && code == 1 {
                let pin = SharedPrefs.store().string(forKey: SharedPrefs.pinKey) ?? ""
                let mac = hmacSha256(key: pin, message: nonce)
                var w = ByteWriter()
                w.u8(AuthStage.response.rawValue); w.u8(0); w.u16(UInt16(mac.count)); w.bytes(mac)
                send(.auth, payload: w.data)
            } else if stage == AuthStage.result.rawValue {
                authed = (code == 1)
                if !authed {
                    finishBroadcastWithError(NSError(
                        domain: "ScreenShare", code: 4,
                        userInfo: [NSLocalizedDescriptionKey: "PC rejected pairing PIN. Check PIN in ScreenShare app or connect via USB-C."]))
                }
            }

        case MsgType.helloAck.rawValue:
            var r = ByteReader(payload)
            _ = r.u8()
            let codec = r.u8()
            _ = r.u16(); _ = r.u16()
            let fps = r.u8()
            let brKbps = r.u32()
            guard r.ok else { return }
            authed = true
            acked = true
            useHEVC = (codec == VideoCodec.hevc.rawValue)
            if fps >= 15 && fps <= 120 { targetFps = Int(fps) }
            if brKbps >= 500 && brKbps <= 120_000 { targetBitrate = Int(brKbps) * 1000 }
            lock.lock(); configSent = false; forceKey = true; lock.unlock()

        case MsgType.setQuality.rawValue:
            var r = ByteReader(payload)
            let brKbps = r.u32(); let maxEdge = r.u16(); let fps = r.u8(); let codec = r.u8(); let qf = r.u8()
            guard r.ok else { return }
            let newHEVC = (codec == 0) ? useHEVC : (codec == VideoCodec.hevc.rawValue)
            let needReset = (newHEVC != useHEVC) || (Int(maxEdge) != targetMaxEdge)
            useHEVC = newHEVC
            targetBitrate = max(1_000_000, min(80_000_000, Int(brKbps) * 1000))
            targetMaxEdge = Int(maxEdge)
            targetFps = max(15, min(120, Int(fps)))
            enableAppAudio = (qf & QualityFlags.appAudio) != 0
            enableMicAudio = (qf & QualityFlags.micAudio) != 0
            forceFullRange = (qf & QualityFlags.fullRange) != 0
            if needReset {
                invalidateEncoder()
            } else if let s = session {
                VTSessionSetProperty(s, key: kVTCompressionPropertyKey_AverageBitRate, value: targetBitrate as CFNumber)
                VTSessionSetProperty(s, key: kVTCompressionPropertyKey_DataRateLimits, value: [targetBitrate * 2 / 8, 1] as CFArray)
                VTSessionSetProperty(s, key: kVTCompressionPropertyKey_ExpectedFrameRate, value: targetFps as CFNumber)
                lock.lock(); forceKey = true; lock.unlock()
            }

        case MsgType.ping.rawValue:
            var r = ByteReader(payload)
            let t1 = r.u64(); let t2 = nowNs()
            var w = ByteWriter()
            w.u64(t1); w.u64(t2); w.u64(nowNs())
            send(.pong, payload: w.data)

        case MsgType.requestKeyframe.rawValue:
            lock.lock(); forceKey = true; lock.unlock()

        case MsgType.bye.rawValue:
            conn?.cancel()

        default: break
        }
    }

    private func startStatsTimer() {
        let t = DispatchSource.makeTimerSource(queue: q)
        t.schedule(deadline: .now() + 1.0, repeating: 1.0)
        t.setEventHandler { [weak self] in
            guard let self = self, self.acked else { return }
            self.lock.lock()
            let avgUs = self.encodeUsCount > 0 ? UInt16(min(65535, self.encodeUsSum / self.encodeUsCount)) : 0
            self.encodeUsSum = 0; self.encodeUsCount = 0
            let drops = self.droppedCount
            self.lock.unlock()
            let therm = UInt8(min(3, ProcessInfo.processInfo.thermalState.rawValue))
            let bl = UIDevice.current.batteryLevel
            let bat: UInt8 = bl >= 0 ? UInt8(min(100, Int((bl * 100.0).rounded()))) : 255
            let chg: UInt8 = (UIDevice.current.batteryState == .charging || UIDevice.current.batteryState == .full) ? 1 : 0
            var w = ByteWriter()
            w.u16(avgUs); w.u32(drops); w.u8(therm); w.u8(bat); w.u8(chg)
            self.send(.stats, payload: w.data)
        }
        t.resume()
        statsTimer = t
    }

    // MARK: - Sample Buffer Entry
    override func processSampleBuffer(_ sampleBuffer: CMSampleBuffer, with sampleBufferType: RPSampleBufferType) {
        autoreleasepool {
            guard acked else { return }
            switch sampleBufferType {
            case .video: handleVideo(sampleBuffer)
            case .audioApp: if enableAppAudio { handleAudio(sampleBuffer, source: .app) }
            case .audioMic: if enableMicAudio { handleAudio(sampleBuffer, source: .mic) }
            @unknown default: break
            }
        }
    }

    // MARK: - Video Capture & Hardware VideoToolbox Encode
    private func computeTargetSize(srcW: Int, srcH: Int) -> (Int, Int) {
        let maxEdge = targetMaxEdge
        if maxEdge <= 0 || max(srcW, srcH) <= maxEdge {
            return (max(2, srcW & ~1), max(2, srcH & ~1))
        }
        let scale = Double(maxEdge) / Double(max(srcW, srcH))
        let nw = max(2, Int((Double(srcW) * scale).rounded()) & ~1)
        let nh = max(2, Int((Double(srcH) * scale).rounded()) & ~1)
        return (nw, nh)
    }

    private func detectColorFlags(pb: CVPixelBuffer) -> UInt32 {
        var flags: UInt32 = VideoFlags.matrixBT709
        if forceFullRange {
            flags |= VideoFlags.fullRange
        } else {
            let pf = CVPixelBufferGetPixelFormatType(pb)
            if pf == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange {
                flags |= VideoFlags.fullRange
            }
        }
        if let m = CVBufferCopyAttachment(pb, kCVImageBufferYCbCrMatrixKey, nil) as? String {
            if m == (kCVImageBufferYCbCrMatrix_ITU_R_601_4 as String) { flags |= VideoFlags.matrixBT601 }
            else if m == (kCVImageBufferYCbCrMatrix_ITU_R_2020 as String) { flags |= VideoFlags.matrixBT2020 }
        }
        return flags
    }

    private func handleVideo(_ sampleBuffer: CMSampleBuffer) {
        guard let pb = CMSampleBufferGetImageBuffer(sampleBuffer) else { return }

        lock.lock()
        let backlog = pending
        let key = forceKey
        lock.unlock()
        if backlog >= 3 && !key {
            lock.lock(); droppedCount &+= 1; lock.unlock()
            return
        }

        if let n = CMGetAttachment(sampleBuffer, key: RPVideoSampleOrientationKey as CFString, attachmentModeOut: nil) as? NSNumber {
            switch CGImagePropertyOrientation(rawValue: n.uint32Value) ?? .up {
            case .right: rotation = 1
            case .down: rotation = 2
            case .left: rotation = 3
            default: rotation = 0
            }
        }

        let srcW = CVPixelBufferGetWidth(pb), srcH = CVPixelBufferGetHeight(pb)
        let (outW, outH) = computeTargetSize(srcW: srcW, srcH: srcH)
        let colorFlags = detectColorFlags(pb: pb)
        if colorFlags != lastColorFlags {
            lastColorFlags = colorFlags
            lock.lock(); configSent = false; forceKey = true; lock.unlock()
        }

        if session == nil || outW != encW || outH != encH || encCodecHEVC != useHEVC {
            makeSession(outW, outH, hevc: useHEVC)
        }
        guard let s = session else { return }

        if rotation != sentRotation {
            lock.lock(); configSent = false; lock.unlock()
            var ow = ByteWriter()
            ow.u8(rotation); ow.u16(UInt16(clamping: outW)); ow.u16(UInt16(clamping: outH))
            send(.orientation, payload: ow.data)
            sentRotation = rotation
        }

        var encodePb = pb
        if outW != srcW || outH != srcH {
            if let scaled = scaleBuffer(pb, width: outW, height: outH) { encodePb = scaled }
        }

        var props: CFDictionary? = nil
        if key {
            props = [kVTEncodeFrameOptionKey_ForceKeyFrame: true] as CFDictionary
            lock.lock(); forceKey = false; lock.unlock()
        }
        lock.lock(); pending += 1; lock.unlock()

        let pts = CMSampleBufferGetPresentationTimeStamp(sampleBuffer)
        let capNs = nowNs()
        let st = VTCompressionSessionEncodeFrame(s, imageBuffer: encodePb, presentationTimeStamp: pts,
                                                 duration: .invalid, frameProperties: props, infoFlagsOut: nil) { [weak self] status, _, sb in
            autoreleasepool {
                guard let self = self else { return }
                let encDone = nowNs()
                self.lock.lock()
                if encDone > capNs {
                    self.encodeUsSum &+= (encDone - capNs) / 1000
                    self.encodeUsCount &+= 1
                }
                self.lock.unlock()
                guard status == noErr, let sb = sb else {
                    self.lock.lock(); self.pending = max(0, self.pending - 1); self.lock.unlock()
                    return
                }
                self.emitVideo(sb, captureNs: capNs, colorFlags: colorFlags)
            }
        }
        if st != noErr {
            lock.lock(); pending = max(0, pending - 1); lock.unlock()
        }
    }

    private func scaleBuffer(_ src: CVPixelBuffer, width: Int, height: Int) -> CVPixelBuffer? {
        if transfer == nil {
            var t: VTPixelTransferSession?
            if VTPixelTransferSessionCreate(allocator: nil, pixelTransferSessionOut: &t) == noErr {
                transfer = t
            }
        }
        if scalePool == nil || poolW != width || poolH != height {
            scalePool = nil
            let attrs: [CFString: Any] = [
                kCVPixelBufferPixelFormatTypeKey: kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                kCVPixelBufferWidthKey: width,
                kCVPixelBufferHeightKey: height,
                kCVPixelBufferIOSurfacePropertiesKey: [:] as [String: Any]
            ]
            CVPixelBufferPoolCreate(nil, nil, attrs as CFDictionary, &scalePool)
            poolW = width
            poolH = height
        }
        guard let t = transfer, let pool = scalePool else { return nil }
        var dst: CVPixelBuffer?
        guard CVPixelBufferPoolCreatePixelBuffer(nil, pool, &dst) == kCVReturnSuccess, let out = dst else { return nil }
        guard VTPixelTransferSessionTransferImage(t, from: src, to: out) == noErr else { return nil }
        return out
    }

    private func makeSession(_ w: Int, _ h: Int, hevc: Bool) {
        invalidateEncoder()
        var s: VTCompressionSession?
        let codec = hevc ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264
        var specDict: [CFString: Any] = [:]
        if #available(iOS 17.4, *) {
            specDict[kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder] = true
        }
        let spec: CFDictionary? = specDict.isEmpty ? nil : (specDict as CFDictionary)
        guard VTCompressionSessionCreate(allocator: nil, width: Int32(w), height: Int32(h), codecType: codec,
                                         encoderSpecification: spec, imageBufferAttributes: nil,
                                         compressedDataAllocator: nil, outputCallback: nil, refcon: nil,
                                         compressionSessionOut: &s) == noErr, let sess = s else {
            if hevc { makeSession(w, h, hevc: false) }  // fallback to H.264 if HEVC unavailable
            return
        }
        func set(_ k: CFString, _ v: CFTypeRef) { VTSessionSetProperty(sess, key: k, value: v) }
        set(kVTCompressionPropertyKey_RealTime, kCFBooleanTrue)
        set(kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse)
        set(kVTCompressionPropertyKey_ProfileLevel, hevc ? kVTProfileLevel_HEVC_Main_AutoLevel : kVTProfileLevel_H264_High_AutoLevel)
        set(kVTCompressionPropertyKey_AverageBitRate, targetBitrate as CFNumber)
        set(kVTCompressionPropertyKey_DataRateLimits, [targetBitrate * 2 / 8, 1] as CFArray)
        set(kVTCompressionPropertyKey_ExpectedFrameRate, targetFps as CFNumber)
        set(kVTCompressionPropertyKey_MaxKeyFrameInterval, (targetFps * 2) as CFNumber)
        set(kVTCompressionPropertyKey_ColorPrimaries, kCVImageBufferColorPrimaries_ITU_R_709_2)
        set(kVTCompressionPropertyKey_TransferFunction, kCVImageBufferTransferFunction_ITU_R_709_2)
        set(kVTCompressionPropertyKey_YCbCrMatrix, kCVImageBufferYCbCrMatrix_ITU_R_709_2)
        VTCompressionSessionPrepareToEncodeFrames(sess)

        lock.lock()
        session = sess; encW = w; encH = h; encCodecHEVC = hevc; configSent = false; forceKey = true
        lock.unlock()
    }

    private func emitVideo(_ sb: CMSampleBuffer, captureNs: UInt64, colorFlags: UInt32) {
        defer { lock.lock(); pending = max(0, pending - 1); lock.unlock() }
        guard let fd = CMSampleBufferGetFormatDescription(sb), let bb = CMSampleBufferGetDataBuffer(sb) else { return }
        var isKey = true
        if let arr = CMSampleBufferGetSampleAttachmentsArray(sb, createIfNecessary: false) as? [[CFString: Any]], let a = arr.first {
            isKey = !((a[kCMSampleAttachmentKey_NotSync] as? Bool) ?? false)
        }

        let isHEVC = encCodecHEVC
        var ps = Data(); var nalLen: Int32 = cachedNalLen; var count = 0
        func getPS(_ i: Int) -> Data? {
            var p: UnsafePointer<UInt8>?; var sz = 0; var cnt = 0; var nl: Int32 = 0
            let r = isHEVC
                ? CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(fd, parameterSetIndex: i, parameterSetPointerOut: &p, parameterSetSizeOut: &sz, parameterSetCountOut: &cnt, nalUnitHeaderLengthOut: &nl)
                : CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fd, parameterSetIndex: i, parameterSetPointerOut: &p, parameterSetSizeOut: &sz, parameterSetCountOut: &cnt, nalUnitHeaderLengthOut: &nl)
            guard r == noErr, let pp = p else { return nil }
            count = cnt; nalLen = nl
            return Data(bytes: pp, count: sz)
        }
        let startCode: [UInt8] = [0, 0, 0, 1]
        if getPS(0) != nil {
            cachedNalLen = nalLen
            for i in 0..<count {
                if let d = getPS(i) { ps.append(contentsOf: startCode); ps.append(d) }
            }
        }
        if isKey && !ps.isEmpty { paramSets = ps }
        if !configSent {
            guard isKey, !paramSets.isEmpty else {
                lock.lock(); forceKey = true; lock.unlock()
                return
            }
            var w = ByteWriter(capacity: 9 + paramSets.count)
            w.u8(isHEVC ? VideoCodec.hevc.rawValue : VideoCodec.h264.rawValue)
            w.u16(UInt16(encW)); w.u16(UInt16(encH))
            w.u8(UInt8(clamping: targetFps)); w.u8(rotation)
            w.u16(UInt16(min(65535, paramSets.count))); w.bytes(paramSets)
            send(.videoConfig, flags: colorFlags, payload: w.data)
            configSent = true
            sentRotation = rotation
        }

        var total = 0; var ptr: UnsafeMutablePointer<Int8>?
        guard CMBlockBufferGetDataPointer(bb, atOffset: 0, lengthAtOffsetOut: nil, totalLengthOut: &total, dataPointerOut: &ptr) == noErr,
              let base = ptr else { return }

        var payload = ByteWriter(capacity: 24 + (isKey ? paramSets.count : 0) + total)
        payload.u64(captureNs); payload.u64(nowNs()); payload.u8(isKey ? 1 : 0)
        // Access Unit Delimiter NAL
        payload.bytes(Data(isHEVC ? [0, 0, 0, 1, 0x46, 0x01, 0x50] : [0, 0, 0, 1, 0x09, 0xF0]))
        if isKey { payload.bytes(paramSets) }

        var off = 0
        let nl = Int(max(1, cachedNalLen))
        while off + nl <= total {
            var len = 0
            for i in 0..<nl { len = (len << 8) | Int(UInt8(bitPattern: base[off + i])) }
            off += nl
            guard len > 0, off + len <= total else { break }
            payload.bytes(Data(startCode))
            payload.bytes(base + off, count: len)
            off += len
        }
        lock.lock(); pending += 1; lock.unlock()
        send(.videoFrame, payload: payload.data, counted: true)
    }

    // MARK: - Audio Capture (Game/App Audio + Microphone -> 48 kHz Stereo PCM S16LE)
    private func handleAudio(_ sb: CMSampleBuffer, source: AudioSource) {
        guard let fd = CMSampleBufferGetFormatDescription(sb),
              let asbdPtr = CMAudioFormatDescriptionGetStreamBasicDescription(fd) else { return }
        let asbd = asbdPtr.pointee
        let frames = CMSampleBufferGetNumSamples(sb)
        guard frames > 0, asbd.mChannelsPerFrame > 0, asbd.mSampleRate > 0 else { return }

        if audioConfigSent[source.rawValue] != true {
            var w = ByteWriter()
            w.u8(1)           // PCM S16LE
            w.u32(48000)      // normalized to 48 kHz
            w.u8(2)           // stereo
            w.u8(source.rawValue)
            send(.audioConfig, payload: w.data)
            audioConfigSent[source.rawValue] = true
        }

        var bufferListSize = 0
        CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer(
            sb, bufferListSizeNeededOut: &bufferListSize, bufferListOut: nil,
            bufferListSize: 0, blockBufferAllocator: nil, blockBufferMemoryAllocator: nil,
            flags: 0, blockBufferOut: nil)
        guard bufferListSize > 0 else { return }

        let ablRaw = UnsafeMutableRawPointer.allocate(byteCount: bufferListSize, alignment: MemoryLayout<AudioBufferList>.alignment)
        defer { ablRaw.deallocate() }
        let ablPtr = ablRaw.bindMemory(to: AudioBufferList.self, capacity: 1)
        var block: CMBlockBuffer?
        let status = CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer(
            sb, bufferListSizeNeededOut: nil, bufferListOut: ablPtr, bufferListSize: bufferListSize,
            blockBufferAllocator: nil, blockBufferMemoryAllocator: nil,
            flags: kCMSampleBufferFlag_AudioBufferList_Assure16ByteAlignment, blockBufferOut: &block)
        guard status == noErr else { return }

        let abl = UnsafeMutableAudioBufferListPointer(ablPtr)
        let isFloat = (asbd.mFormatFlags & kAudioFormatFlagIsFloat) != 0
        let isNonInterleaved = (asbd.mFormatFlags & kAudioFormatFlagIsNonInterleaved) != 0
        let isBigEndian = (asbd.mFormatFlags & kAudioFormatFlagIsBigEndian) != 0
        let bits = asbd.mBitsPerChannel
        let ch = Int(asbd.mChannelsPerFrame)
        let outFrames = (asbd.mSampleRate == 48000) ? frames : max(1, Int((Double(frames) * 48000.0 / asbd.mSampleRate).rounded()))

        @inline(__always)
        func sampleAsFloat(bufIdx: Int, frameIdx: Int, chIdx: Int) -> Float {
            guard bufIdx < abl.count, let mData = abl[bufIdx].mData else { return 0 }
            let byteSize = Int(abl[bufIdx].mDataByteSize)
            let sampleIdx = isNonInterleaved ? frameIdx : (frameIdx * ch + chIdx)
            if isFloat && bits == 32 {
                let off = sampleIdx * 4
                guard off + 4 <= byteSize else { return 0 }
                let raw = mData.load(fromByteOffset: off, as: UInt32.self)
                let v = isBigEndian ? UInt32(bigEndian: raw) : UInt32(littleEndian: raw)
                return Float(bitPattern: v)
            } else if !isFloat && bits == 16 {
                let off = sampleIdx * 2
                guard off + 2 <= byteSize else { return 0 }
                let raw = mData.load(fromByteOffset: off, as: Int16.self)
                let v = isBigEndian ? Int16(bigEndian: raw) : Int16(littleEndian: raw)
                return Float(v) / 32768.0
            }
            return 0
        }

        var pcm = Data(capacity: outFrames * 4)
        for i in 0..<outFrames {
            let srcIdx = (asbd.mSampleRate == 48000) ? i : min(frames - 1, Int(Double(i) * asbd.mSampleRate / 48000.0))
            let lBuf = 0
            let rBuf = (isNonInterleaved && ch >= 2 && abl.count >= 2) ? 1 : 0
            let l = max(-1.0, min(1.0, sampleAsFloat(bufIdx: lBuf, frameIdx: srcIdx, chIdx: 0)))
            let r = (ch >= 2) ? max(-1.0, min(1.0, sampleAsFloat(bufIdx: rBuf, frameIdx: srcIdx, chIdx: 1))) : l
            var li = Int16(l * 32767.0).littleEndian
            var ri = Int16(r * 32767.0).littleEndian
            withUnsafeBytes(of: &li) { pcm.append(contentsOf: $0) }
            withUnsafeBytes(of: &ri) { pcm.append(contentsOf: $0) }
        }
        guard !pcm.isEmpty else { return }

        var w = ByteWriter(capacity: 9 + pcm.count)
        w.u64(nowNs())
        w.u8(source.rawValue)
        w.bytes(pcm)
        send(.audioFrame, payload: w.data)
    }
}
