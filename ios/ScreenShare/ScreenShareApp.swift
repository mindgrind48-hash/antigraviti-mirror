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
    let detail: String
}

/// Discovers Windows PCs running ScreenShare Receiver via both Bonjour (_screenshare._tcp) and UDP beacon (5006).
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
                        self.found["bonjour:\(clean)"] = DiscoveredPC(id: "bonjour:\(clean)", name: clean, detail: "Bonjour • Wi-Fi/LAN")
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
                    self.found["udp:\(hostName)"] = DiscoveredPC(id: "udp:\(hostName)", name: hostName, detail: "Direct LAN\(pinNote)")
                    self.pcs = Array(self.found.values).sorted { $0.name < $1.name }
                }
                c.cancel()
            }
        }
        l.start(queue: .main)
        udpListener = l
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
    @State private var manualIp = SharedPrefs.store().string(forKey: SharedPrefs.manualIpKey) ?? ""
    @State private var pin = SharedPrefs.store().string(forKey: SharedPrefs.pinKey) ?? ""
    @State private var showMic = SharedPrefs.store().bool(forKey: SharedPrefs.micKey)
    @State private var showAdvanced = false

    var body: some View {
        NavigationView {
            ScrollView {
                VStack(spacing: 18) {
                    // Header Card
                    VStack(spacing: 10) {
                        ZStack {
                            RoundedRectangle(cornerRadius: 22)
                                .fill(LinearGradient(colors: [.blue, .purple], startPoint: .topLeading, endPoint: .bottomTrailing))
                                .frame(width: 72, height: 72)
                            Image(systemName: "rectangle.on.rectangle.angled")
                                .font(.system(size: 32, weight: .semibold))
                                .foregroundColor(.white)
                        }
                        Text("ScreenShare Pro")
                            .font(.title.bold())
                        Text("Ultra-low-latency HEVC screen + audio mirroring for Windows 11 & OBS")
                            .font(.subheadline)
                            .foregroundColor(.secondary)
                            .multilineTextAlignment(.center)
                    }
                    .padding(.top, 8)

                    // USB-C Plug-and-Play Badge
                    HStack(spacing: 12) {
                        Image(systemName: "cable.connector")
                            .font(.title2)
                            .foregroundColor(.green)
                        VStack(alignment: .leading, spacing: 2) {
                            Text("USB-C Wired Mode Ready")
                                .font(.subheadline.bold())
                            Text("Connect via USB-C cable with Apple Devices installed on Windows 11. Zero Wi-Fi needed & charges while streaming.")
                                .font(.caption)
                                .foregroundColor(.secondary)
                        }
                        Spacer()
                    }
                    .padding()
                    .background(Color(.secondarySystemBackground))
                    .cornerRadius(14)

                    // Start Button
                    Button {
                        SharedPrefs.store().set(manualIp, forKey: SharedPrefs.manualIpKey)
                        SharedPrefs.store().set(pin, forKey: SharedPrefs.pinKey)
                        SharedPrefs.store().set(showMic, forKey: SharedPrefs.micKey)
                        trigger += 1
                    } label: {
                        HStack(spacing: 10) {
                            Image(systemName: "play.circle.fill").font(.title2)
                            Text("Start Mirroring").font(.headline)
                        }
                        .frame(maxWidth: .infinity)
                        .padding(.vertical, 6)
                    }
                    .buttonStyle(.borderedProminent)
                    .controlSize(.large)
                    .tint(.blue)

                    Text("Choose “ScreenShare” in the iOS popup and tap Start Broadcast.\nSwitch resolution, HEVC/H.264, bitrate, audio & OBS clean mode live from your Windows PC.")
                        .font(.caption)
                        .foregroundColor(.secondary)
                        .multilineTextAlignment(.center)

                    // Discovered PCs
                    GroupBox {
                        VStack(alignment: .leading, spacing: 8) {
                            if pcBrowser.pcs.isEmpty {
                                HStack {
                                    ProgressView().padding(.trailing, 4)
                                    Text("Searching for PCs on Wi-Fi / LAN…")
                                        .font(.footnote)
                                        .foregroundColor(.secondary)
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
                                    .padding(.vertical, 2)
                                }
                            }
                        }
                        .frame(maxWidth: .infinity, alignment: .leading)
                    } label: {
                        Label("PCs Found on Network", systemImage: "wifi")
                    }

                    // Options
                    DisclosureGroup("Connection Options (Optional)", isExpanded: $showAdvanced) {
                        VStack(alignment: .leading, spacing: 12) {
                            Toggle("Show Microphone Option in Picker", isOn: $showMic)
                                .font(.subheadline)
                            VStack(alignment: .leading, spacing: 4) {
                                Text("Manual PC IP (fallback if Wi-Fi blocks discovery)").font(.caption).foregroundColor(.secondary)
                                TextField("e.g. 192.168.1.42", text: $manualIp)
                                    .textFieldStyle(.roundedBorder)
                                    .keyboardType(.numbersAndPunctuation)
                                    .autocapitalization(.none)
                            }
                            VStack(alignment: .leading, spacing: 4) {
                                Text("LAN Pairing PIN (leave empty if disabled on PC)").font(.caption).foregroundColor(.secondary)
                                SecureField("Optional PIN", text: $pin)
                                    .textFieldStyle(.roundedBorder)
                            }
                        }
                        .padding(.top, 8)
                    }
                    .padding()
                    .background(Color(.secondarySystemBackground))
                    .cornerRadius(14)

                    BroadcastPicker(trigger: $trigger, showMic: showMic)
                        .frame(width: 1, height: 1)
                }
                .padding()
            }
            .navigationBarHidden(true)
        }
        .navigationViewStyle(.stack)
        .onAppear { pcBrowser.start() }
    }
}
