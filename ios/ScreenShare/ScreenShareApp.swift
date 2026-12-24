import SwiftUI
import ReplayKit
import Network

@main
struct ScreenShareApp: App {
    var body: some Scene {
        WindowGroup {
            ContentView()
                .preferredColorScheme(.dark)
        }
    }
}

struct DiscoveredPC: Identifiable, Hashable {
    let id: String
    let name: String
    let ip: String
    let detail: String
}

/// Discovers Windows PCs via Bonjour (_screenshare._tcp) and UDP beacon (5006),
/// and pushes synced toggles straight to TCP 5009 (zero App Groups needed for free Apple IDs!).
final class PCBrowser: ObservableObject {
    @Published var pcs: [DiscoveredPC] = []
    private var browser: NWBrowser?
    private var udpListener: NWListener?
    private var found = [String: DiscoveredPC]()

    func start() {
        startBonjour()
        startBeacon()
    }

    private func startBonjour() {
        browser?.cancel()
        let b = NWBrowser(for: .bonjour(type: "_screenshare._tcp", domain: nil), using: .tcp)
        b.browseResultsChangedHandler = { [weak self] results, _ in
            DispatchQueue.main.async {
                guard let self = self else { return }
                for r in results {
                    if case let .service(name, _, _, _) = r.endpoint {
                        let clean = name.replacingOccurrences(of: "ScreenShare-", with: "")
                        self.found["bonjour:\(clean)"] = DiscoveredPC(id: "bonjour:\(clean)", name: clean, ip: "", detail: "Bonjour • Wi-Fi/LAN")
                    }
                }
                self.pcs = Array(self.found.values).sorted { $0.name < $1.name }
            }
        }
        b.start(queue: .main)
        browser = b
    }

    private func startBeacon() {
        udpListener?.cancel()
        let udpParams = NWParameters.udp
        udpParams.allowLocalEndpointReuse = true
        guard let port = NWEndpoint.Port(rawValue: SSPorts.udpBeacon),
              let l = try? NWListener(using: udpParams, on: port) else { return }
        l.newConnectionHandler = { [weak self] c in
            c.start(queue: .main)
            c.receiveMessage { [weak self] data, _, _, _ in
                if let self = self, let data = data, let text = String(data: data, encoding: .utf8),
                   text.hasPrefix("SSBEACON1|") {
                    let parts = text.split(separator: "|")
                    let hostName = parts.count >= 3 ? String(parts[2]) : "Windows PC"
                    let pinNote = (parts.count >= 4 && parts[3] == "1") ? " • PIN" : ""
                    var senderIp = ""
                    if case let .hostPort(host, _) = c.endpoint {
                        senderIp = "\(host)"
                    }
                    self.found["udp:\(hostName)"] = DiscoveredPC(
                        id: "udp:\(hostName)", name: hostName, ip: senderIp, detail: "Direct LAN \(senderIp)\(pinNote)")
                    self.pcs = Array(self.found.values).sorted { $0.name < $1.name }
                }
                c.cancel()
            }
        }
        l.start(queue: .main)
        udpListener = l
    }

    /// Pushes all iOS app toggles directly to the Windows Receiver (TCP 5009) — works on free Apple IDs!
    func syncPrefsToPC(manualIp: String, payload: String) {
        var targets = pcs.compactMap { $0.ip.isEmpty ? nil : $0.ip }
        let m = manualIp.trimmingCharacters(in: .whitespaces)
        if !m.isEmpty && !targets.contains(m) { targets.append(m) }
        guard let port = NWEndpoint.Port(rawValue: SSPorts.prefsTcp), let data = payload.data(using: .utf8) else { return }
        for ip in targets {
            let c = NWConnection(host: NWEndpoint.Host(ip), port: port, using: .tcp)
            c.stateUpdateHandler = { st in
                if case .ready = st {
                    c.send(content: data, completion: .contentProcessed { _ in c.cancel() })
                } else if case .failed = st {
                    c.cancel()
                }
            }
            c.start(queue: .global(qos: .utility))
        }
    }
}

struct BroadcastPicker: UIViewRepresentable {
    @Binding var trigger: Int
    var showMic: Bool

    func makeUIView(context: Context) -> RPSystemBroadcastPickerView {
        let v = RPSystemBroadcastPickerView(frame: CGRect(x: 0, y: 0, width: 1, height: 1))
        let baseId = Bundle.main.bundleIdentifier ?? "com.filmybro.screenshare"
        v.preferredExtension = "\(baseId).broadcast"
        v.showsMicrophoneButton = showMic
        v.alpha = 0.01
        return v
    }

    func updateUIView(_ v: RPSystemBroadcastPickerView, context: Context) {
        v.showsMicrophoneButton = showMic
        guard trigger > context.coordinator.last else { return }
        context.coordinator.last = trigger
        for sub in v.subviews {
            if let b = sub as? UIButton { b.sendActions(for: .touchUpInside) }
        }
    }

    func makeCoordinator() -> Coordinator { Coordinator() }
    final class Coordinator { var last = 0 }
}

struct ContentView: View {
    @StateObject private var pcBrowser = PCBrowser()
    @State private var trigger = 0
    @State private var showGuide = false
    @State private var syncBadge = ""

    // ALL toggles synced directly with Windows Receiver v2.0!
    @State private var codec = SharedPrefs.store().object(forKey: SharedPrefs.codecKey) as? Int ?? 2
    @State private var maxEdge = SharedPrefs.store().object(forKey: SharedPrefs.maxEdgeKey) as? Int ?? 0
    @State private var fps = SharedPrefs.store().object(forKey: SharedPrefs.fpsKey) as? Int ?? 60
    @State private var latency = SharedPrefs.store().object(forKey: SharedPrefs.latencyKey) as? Int ?? 0
    @State private var bitrate = Double(SharedPrefs.store().object(forKey: SharedPrefs.bitrateKey) as? Int ?? 35)
    @State private var colorMode = SharedPrefs.store().object(forKey: SharedPrefs.colorKey) as? Int ?? 0
    @State private var rotMode = SharedPrefs.store().object(forKey: SharedPrefs.rotModeKey) as? Int ?? 0
    @State private var appAudio = SharedPrefs.store().object(forKey: SharedPrefs.appAudioKey) as? Bool ?? true
    @State private var micAudio = SharedPrefs.store().object(forKey: SharedPrefs.micAudioKey) as? Bool ?? false
    @State private var manualIp = SharedPrefs.store().string(forKey: SharedPrefs.manualIpKey) ?? ""

    private func pushPrefs() {
        let s = SharedPrefs.store()
        s.set(codec, forKey: SharedPrefs.codecKey)
        s.set(maxEdge, forKey: SharedPrefs.maxEdgeKey)
        s.set(fps, forKey: SharedPrefs.fpsKey)
        s.set(latency, forKey: SharedPrefs.latencyKey)
        s.set(Int(bitrate), forKey: SharedPrefs.bitrateKey)
        s.set(colorMode, forKey: SharedPrefs.colorKey)
        s.set(rotMode, forKey: SharedPrefs.rotModeKey)
        s.set(appAudio, forKey: SharedPrefs.appAudioKey)
        s.set(micAudio, forKey: SharedPrefs.micAudioKey)
        s.set(manualIp, forKey: SharedPrefs.manualIpKey)

        let payload = """
        codec=\(codec)
        maxEdge=\(maxEdge)
        fps=\(fps)
        latency=\(latency)
        bitrate=\(Int(bitrate))
        color=\(colorMode)
        rotMode=\(rotMode)
        appAudio=\(appAudio ? 1 : 0)
        micAudio=\(micAudio ? 1 : 0)
        """
        pcBrowser.syncPrefsToPC(manualIp: manualIp, payload: payload)
        syncBadge = "Synced to PC"
    }

    var body: some View {
        NavigationView {
            ScrollView {
                VStack(spacing: 16) {
                    // Header
                    VStack(spacing: 8) {
                        ZStack {
                            RoundedRectangle(cornerRadius: 20)
                                .fill(LinearGradient(colors: [.blue, .purple], startPoint: .topLeading, endPoint: .bottomTrailing))
                                .frame(width: 64, height: 64)
                            Image(systemName: "rectangle.on.rectangle.angled")
                                .font(.system(size: 28, weight: .semibold)).foregroundColor(.white)
                        }
                        Text("ScreenShare Pro v2.0").font(.title2.bold())
                        Text("iPhone 17 Pro Max -> Windows 11 & OBS").font(.caption).foregroundColor(.secondary)
                    }
                    .padding(.top, 4)

                    // Start Mirroring Button
                    Button {
                        pushPrefs()
                        trigger += 1
                    } label: {
                        HStack(spacing: 10) {
                            Image(systemName: "play.circle.fill").font(.title2)
                            Text("Start Mirroring").font(.headline)
                        }
                        .frame(maxWidth: .infinity).padding(.vertical, 6)
                    }
                    .buttonStyle(.borderedProminent).controlSize(.large).tint(.blue)

                    // Quality, Latency, FPS & Bitrate Controls (Synced Live!)
                    GroupBox {
                        VStack(alignment: .leading, spacing: 12) {
                            HStack {
                                Text("Resolution").font(.subheadline)
                                Spacer()
                                Picker("", selection: $maxEdge) {
                                    Text("Max").tag(0)
                                    Text("1440p").tag(2560)
                                    Text("1080p").tag(1920)
                                    Text("720p").tag(1280)
                                }.pickerStyle(.segmented).frame(maxWidth: 230)
                                .onChange(of: maxEdge) { _ in pushPrefs() }
                            }
                            HStack {
                                Text("FPS").font(.subheadline)
                                Spacer()
                                Picker("", selection: $fps) {
                                    Text("30").tag(30)
                                    Text("60").tag(60)
                                    Text("120 Exp").tag(120)
                                }.pickerStyle(.segmented).frame(maxWidth: 210)
                                .onChange(of: fps) { _ in pushPrefs() }
                            }
                            HStack {
                                Text("Latency").font(.subheadline)
                                Spacer()
                                Picker("", selection: $latency) {
                                    Text("Ultra-Low").tag(0)
                                    Text("Balanced").tag(1)
                                    Text("Smooth").tag(2)
                                }.pickerStyle(.segmented).frame(maxWidth: 230)
                                .onChange(of: latency) { _ in pushPrefs() }
                            }
                            VStack(alignment: .leading, spacing: 4) {
                                HStack {
                                    Text("Bitrate").font(.subheadline)
                                    Spacer()
                                    Text("\(Int(bitrate)) Mbps").font(.subheadline.monospacedDigit()).foregroundColor(.blue)
                                }
                                Slider(value: $bitrate, in: 5...100, step: 5) { editing in
                                    if !editing { pushPrefs() }
                                }
                            }
                            HStack {
                                Text("Codec").font(.subheadline)
                                Spacer()
                                Picker("", selection: $codec) {
                                    Text("HEVC (H.265)").tag(2)
                                    Text("H.264").tag(1)
                                }.pickerStyle(.segmented).frame(maxWidth: 210)
                                .onChange(of: codec) { _ in pushPrefs() }
                            }
                            HStack {
                                Text("Color").font(.subheadline)
                                Spacer()
                                Picker("", selection: $colorMode) {
                                    Text("Auto").tag(0)
                                    Text("Full").tag(1)
                                    Text("Limited").tag(2)
                                }.pickerStyle(.segmented).frame(maxWidth: 210)
                                .onChange(of: colorMode) { _ in pushPrefs() }
                            }
                            HStack {
                                Text("Rotation Fix").font(.subheadline)
                                Spacer()
                                Picker("", selection: $rotMode) {
                                    Text("Auto (Fixed)").tag(0)
                                    Text("Flip Land 180°").tag(1)
                                    Text("0°").tag(2)
                                    Text("90°").tag(3)
                                    Text("180°").tag(4)
                                    Text("270°").tag(5)
                                }.pickerStyle(.menu)
                                .onChange(of: rotMode) { _ in pushPrefs() }
                            }
                            Toggle("Internal Game / App Audio", isOn: $appAudio).font(.subheadline)
                                .onChange(of: appAudio) { _ in pushPrefs() }
                            Toggle("Microphone Audio", isOn: $micAudio).font(.subheadline)
                                .onChange(of: micAudio) { _ in pushPrefs() }
                        }
                    } label: {
                        HStack {
                            Label("Stream Toggles (Live Sync)", systemImage: "slider.horizontal.3")
                            Spacer()
                            if !syncBadge.isEmpty {
                                Text(syncBadge).font(.caption2).foregroundColor(.green)
                            }
                        }
                    }

                    // PCs Found & Manual IP
                    GroupBox {
                        VStack(alignment: .leading, spacing: 8) {
                            if pcBrowser.pcs.isEmpty {
                                HStack {
                                    ProgressView().padding(.trailing, 4)
                                    Text("Searching for Windows PC… (USB-C connects automatically)")
                                        .font(.caption).foregroundColor(.secondary)
                                }
                            } else {
                                ForEach(pcBrowser.pcs) { pc in
                                    HStack {
                                        Image(systemName: "desktopcomputer").foregroundColor(.blue)
                                        VStack(alignment: .leading) {
                                            Text(pc.name).font(.subheadline.bold())
                                            Text(pc.detail).font(.caption2).foregroundColor(.secondary)
                                        }
                                        Spacer()
                                        Image(systemName: "checkmark.circle.fill").foregroundColor(.green)
                                    }
                                }
                            }
                            TextField("Optional PC IP (e.g. 192.168.1.42)", text: $manualIp)
                                .textFieldStyle(.roundedBorder)
                                .keyboardType(.numbersAndPunctuation)
                                .autocapitalization(.none)
                            Button("Sync Toggles to PC Now") { pushPrefs() }
                                .font(.caption.bold())
                        }
                    } label: {
                        Label("Windows PC Connection", systemImage: "cable.connector")
                    }

                    // Honest Apple Limits Button
                    Button {
                        showGuide = true
                    } label: {
                        Label("Apple Official Limits & Engine Guide (AirPlay 4K / USB)", systemImage: "info.circle")
                            .font(.footnote)
                    }
                    .padding(.bottom, 8)

                    BroadcastPicker(trigger: $trigger, showMic: micAudio).frame(width: 1, height: 1)
                }
                .padding()
            }
            .navigationBarHidden(true)
            .sheet(isPresented: $showGuide) {
                NavigationView {
                    List {
                        Section("Why ReplayKit Isn't 1320x2868 @ 120 fps") {
                            Text("Apple's official iOS screen-capture daemon (replayd) hard-caps ReplayKit Broadcast Extensions to ~50 MB RAM, ~1920px max edge (downscaled internally), and 60 fps max—even on iPhone 17 Pro Max.")
                            Text("Apple also caps AirPlay 2 and even physical USB-C HDMI DisplayPort adapters on ALL iPhones at 60 Hz max (120 Hz output is currently iPad Pro only).")
                        }
                        Section("3 Engines Built Into Windows Receiver v2.0") {
                            Text("1. ScreenShare App (this .ipa): USB-C usbmuxd + Wi-Fi, ultra-low latency rate control, zero driver conflicts, works alongside Apple Devices.")
                            Text("2. AirPlay 2 (UxPlay 4K HEVC): Zero IPA needed! Cast from Control Center -> Screen Mirroring up to 4K HEVC (60 fps max).")
                            Text("3. QuickTime USB (no-app): Bypasses ReplayKit's 50 MB & 1920px cap using raw USB bulk transfer (requires WinUSB/libusb driver replacing Apple's USB driver).")
                        }
                        Section("OBS Studio Import Modes") {
                            Text("• Spout2 GPU Output: 0% CPU, <0.05 ms VRAM sharing (best!).\n• Virtual Camera: Native Video Capture Device in OBS, Discord, Zoom.\n• Window Capture: WGC Flip (no tearing) OR BitBlt-Safe GDI fallback for zero black screens.\n• HTTP MJPEG: http://127.0.0.1:5008/stream.")
                        }
                    }
                    .navigationTitle("Limits & Engines")
                    .toolbar { Button("Done") { showGuide = false } }
                }
            }
        }
        .navigationViewStyle(.stack)
        .onAppear { pcBrowser.start() }
    }
}
