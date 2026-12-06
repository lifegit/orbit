// Throwaway prototype: measure BLE-only round trips and reconnect time on two Macs.
import CoreBluetooth
import CoreGraphics
import CryptoKit
import Foundation
import Network
import Security

private let bridgeMode = CommandLine.arguments.dropFirst().first?.hasPrefix("tunnel-") == true
private let serviceID = CBUUID(string: bridgeMode ? "765B6706-4589-4BCC-875A-9ADE4BF8A0B9" : "765B66C6-4589-4BCC-875A-9ADE4BF8A0B9")
private let psmID = CBUUID(string: "765B66C7-4589-4BCC-875A-9ADE4BF8A0B9")
private let beaconName = bridgeMode ? "OrbNET4" : "OrbCRT"
private let relayProbeCount = 5
private func relayWorstRTT(_ samples: [Int64]) -> Int64 {
    let worst = samples.max()!
    FileHandle.standardError.write(Data("route probe: worst-rtt-ns=\(worst)\n".utf8))
    return worst
}

private let relayProbePrefix = Data("Orbit BLE relay probe".utf8)

private func relayProbeFrame(_ sequence: Int) -> Data {
    relayProbePrefix + Data([UInt8(sequence)])
}

private let sampleCount = 200
private let rounds = 3

private func now() -> TimeInterval { ProcessInfo.processInfo.systemUptime }
private func fail(_ reason: String, status: Int32 = 1) -> Never {
    FileHandle.standardError.write(Data("Error: \(reason)\n".utf8))
    exit(status)
}

private func recoverable(_ reason: String) -> Never {
    fail(reason, status: bridgeMode ? 75 : 1)
}

private func describe(_ error: Error?) -> String {
    guard let error = error as NSError? else { return "no error details" }
    return "\(error.domain) code=\(error.code): \(error.localizedDescription)"
}

private func summary(_ samples: [Double]) -> String {
    let sorted = samples.sorted()
    func percentile(_ p: Double) -> Double { sorted[max(0, Int(ceil(p * Double(sorted.count))) - 1)] }
    let mean = samples.reduce(0, +) / Double(samples.count)
    let deviation = sqrt(samples.reduce(0) { $0 + pow($1 - mean, 2) } / Double(samples.count))
    return String(format: "min %.2f | p50 %.2f | p95 %.2f | p99 %.2f | max %.2f | jitter (stddev) %.2f ms",
                  sorted[0], percentile(0.5), percentile(0.95), percentile(0.99), sorted.last!, deviation)
}

private let frameSize = 32
private let maxPayload = 512
private let relayPort: NWEndpoint.Port = 24820
private let serverPort = ProcessInfo.processInfo.environment["ORBIT_BLE_SERVER_PORT"]
    .flatMap(UInt16.init).flatMap(NWEndpoint.Port.init(rawValue:)) ?? 24800
private let startRelay = Data([1])
private let relayDataTag: UInt8 = 0
private let relayHealthTag: UInt8 = 2

private enum PairingError: Error {
    case invalidFrame
    case unexpectedSequence
}

private struct Pairing {
    let key: SymmetricKey
    let listener: Bool
    let challenge: Data
    private var sendKey: SymmetricKey?
    private var receiveKey: SymmetricKey?
    private var sendSequence: UInt32 = 0
    private var receiveSequence: UInt32 = 0
    private var sentRecords: UInt64 = 0
    private var receivedRecords: UInt64 = 0

    init(key: SymmetricKey, listener: Bool, challenge: Data = randomBytes()) {
        self.key = key
        self.listener = listener
        self.challenge = challenge
    }

    var ready: Bool { receiveKey != nil }

    mutating func bind(_ peerChallenge: Data) {
        let salt = listener ? challenge + peerChallenge : peerChallenge + challenge
        func derive(_ direction: String) -> SymmetricKey {
            HKDF<SHA256>.deriveKey(inputKeyMaterial: key, salt: salt,
                                  info: Data("Orbit BLE probe v5/\(direction)".utf8), outputByteCount: 32)
        }
        sendKey = derive(listener ? "listener-to-probe" : "probe-to-listener")
        receiveKey = derive(listener ? "probe-to-listener" : "listener-to-probe")
    }

    mutating func seal(_ sequence: UInt8) throws -> Data {
        guard let sendKey, UInt32(sequence) == sendSequence else { throw PairingError.unexpectedSequence }
        let payload = Data([0, 0, 0, sequence])
        let frame = try ChaChaPoly.seal(payload, using: sendKey).combined
        sendSequence += 1
        return frame
    }

    mutating func open(_ frame: Data) throws -> UInt8 {
        guard frame.count == frameSize, let receiveKey else { throw PairingError.invalidFrame }
        let payload = try ChaChaPoly.open(ChaChaPoly.SealedBox(combined: frame), using: receiveKey)
        guard payload.count == 4, payload.prefix(3).allSatisfy({ $0 == 0 }),
              let sequence = payload.last, UInt32(sequence) == receiveSequence else {
            throw PairingError.unexpectedSequence
        }
        receiveSequence += 1
        return sequence
    }

    mutating func sealPayload(_ data: Data) throws -> Data {
        guard let sendKey, (1...maxPayload).contains(data.count) else { throw PairingError.invalidFrame }
        let sequence = withUnsafeBytes(of: sentRecords.bigEndian) { Data($0) }
        let record = try ChaChaPoly.seal(sequence + data, using: sendKey).combined
        sentRecords += 1
        return record
    }

    mutating func openPayload(_ record: Data) throws -> Data {
        guard let receiveKey, (37...(maxPayload + 36)).contains(record.count) else {
            throw PairingError.invalidFrame
        }
        let data = try ChaChaPoly.open(ChaChaPoly.SealedBox(combined: record), using: receiveKey)
        let sequence = withUnsafeBytes(of: receivedRecords.bigEndian) { Data($0) }
        guard data.starts(with: sequence) else { throw PairingError.unexpectedSequence }
        receivedRecords += 1
        return Data(data.dropFirst(8))
    }

}

private func randomBytes() -> Data {
    SymmetricKey(size: .bits256).withUnsafeBytes { Data($0) }
}

private struct Identity {
    let signingKey: SecKey
    let certificate: Data
    let trusted: Set<String>

    init(directory: URL) throws {
        let pem = directory.appendingPathComponent("orbit.pem")
        let contents = try String(contentsOf: pem, encoding: .utf8)
        guard let start = contents.range(of: "-----BEGIN CERTIFICATE-----"),
              let end = contents.range(of: "-----END CERTIFICATE-----", range: start.upperBound..<contents.endIndex),
              let der = Data(base64Encoded: String(contents[start.upperBound..<end.lowerBound]),
                             options: .ignoreUnknownCharacters),
              SecCertificateCreateWithData(nil, der as CFData) != nil else {
            throw PairingError.invalidFrame
        }
        certificate = der

        guard let start = contents.range(of: "-----BEGIN PRIVATE KEY-----"),
              let end = contents.range(of: "-----END PRIVATE KEY-----", range: start.upperBound..<contents.endIndex),
              let keyData = Data(base64Encoded: String(contents[start.upperBound..<end.lowerBound]),
                                 options: .ignoreUnknownCharacters) else {
            throw PairingError.invalidFrame
        }
        var format = SecExternalFormat.formatUnknown
        var type = SecExternalItemType.itemTypePrivateKey
        var items: CFArray?
        let status = SecItemImport(keyData as CFData, nil, &format, &type, [], nil, nil, &items)
        guard status == errSecSuccess, let keys = items as? [SecKey], let key = keys.first else {
            throw NSError(domain: NSOSStatusErrorDomain, code: Int(status))
        }
        signingKey = key

        let hashes = ["trusted-clients", "trusted-servers"].flatMap { filename -> [String] in
            guard let lines = try? String(contentsOf: directory.appendingPathComponent(filename), encoding: .utf8) else {
                return []
            }
            return lines.split(whereSeparator: \.isNewline).compactMap { line in
                guard line.hasPrefix("v2:sha256:") else { return nil }
                let hash = line.dropFirst("v2:sha256:".count).trimmingCharacters(in: .whitespaces).lowercased()
                return hash.count == 64 ? hash : nil
            }
        }
        trusted = Set(hashes)
    }

    static func fingerprint(_ der: Data) -> String {
        SHA256.hash(data: der).map { String(format: "%02x", $0) }.joined()
    }

    func sign(_ transcript: Data) throws -> Data {
        let algorithms: [SecKeyAlgorithm] = [.rsaSignatureMessagePKCS1v15SHA256, .ecdsaSignatureMessageX962SHA256]
        guard let algorithm = algorithms.first(where: { SecKeyIsAlgorithmSupported(signingKey, .sign, $0) }),
              let signature = SecKeyCreateSignature(signingKey, algorithm, transcript as CFData, nil),
              CFDataGetLength(signature) <= 1024 else {
            throw PairingError.invalidFrame
        }
        return signature as Data
    }
}

private struct CertificateHandshake {
    let identity: Identity
    let listener: Bool
    let ephemeral = Curve25519.KeyAgreement.PrivateKey()
    let challenge = randomBytes()
    private var peerKey: SecKey?
    private var transcript: Data?
    private var session: Pairing?

    init(identity: Identity, listener: Bool) {
        self.identity = identity
        self.listener = listener
    }

    var hello: Data { ephemeral.publicKey.rawRepresentation + challenge + identity.certificate }
    var hasPeerHello: Bool { transcript != nil }
    private(set) var peerFingerprint: String?
    private(set) var peerName = ""

    private func proofInput(_ transcript: Data, fromListener: Bool) -> Data {
        transcript + Data([fromListener ? 1 : 0])
    }

    mutating func acceptHello(_ peerHello: Data) throws -> Data {
        guard transcript == nil, peerHello.count > 64, peerHello.count <= 4096 else {
            throw PairingError.invalidFrame
        }
        let der = Data(peerHello.dropFirst(64))
        let fingerprint = Identity.fingerprint(der)
        let selected = ProcessInfo.processInfo.environment["ORBIT_BLE_EXPECTED_PEER"]
        let pairingRequested = bridgeMode && ProcessInfo.processInfo.environment["ORBIT_BLE_PAIRING"] == "1"
        let rejected = ProcessInfo.processInfo.environment["ORBIT_BLE_REJECTED_PEERS"]?.split(separator: ",") ?? []
        guard !rejected.contains(Substring(fingerprint)),
              identity.trusted.contains(fingerprint) || pairingRequested,
              listener || selected == nil || selected == fingerprint else {
            throw NSError(domain: "Orbit BLE", code: 1,
                          userInfo: [NSLocalizedDescriptionKey: "untrusted Orbit certificate SHA-256 \(fingerprint)"])
        }
        guard let cert = SecCertificateCreateWithData(nil, der as CFData),
              let verificationKey = SecCertificateCopyKey(cert) else {
            throw PairingError.invalidFrame
        }
        peerKey = verificationKey
        peerName = (SecCertificateCopySubjectSummary(cert) as String?) ?? ""
        peerFingerprint = fingerprint
        let remote = try Curve25519.KeyAgreement.PublicKey(rawRepresentation: peerHello.prefix(32))
        let shared = try ephemeral.sharedSecretFromKeyAgreement(with: remote)
        let first = Data(SHA256.hash(data: listener ? hello : peerHello))
        let second = Data(SHA256.hash(data: listener ? peerHello : hello))
        let transcript = Data("Orbit BLE certificate handshake v5".utf8) + first + second
        self.transcript = transcript
        let secret = shared.hkdfDerivedSymmetricKey(using: SHA256.self, salt: Data(SHA256.hash(data: transcript)),
                                                   sharedInfo: Data("Orbit BLE traffic".utf8), outputByteCount: 32)
        var pairing = Pairing(key: secret, listener: listener, challenge: challenge)
        pairing.bind(Data(peerHello[32..<64]))
        session = pairing
        return try identity.sign(proofInput(transcript, fromListener: listener))
    }

    mutating func acceptProof(_ proof: Data) throws -> Pairing {
        guard let peerKey, let transcript, let session, !proof.isEmpty, proof.count <= 1024 else {
            throw PairingError.invalidFrame
        }
        let algorithms: [SecKeyAlgorithm] = [.rsaSignatureMessagePKCS1v15SHA256, .ecdsaSignatureMessageX962SHA256]
        guard algorithms.contains(where: {
            SecKeyIsAlgorithmSupported(peerKey, .verify, $0) &&
            SecKeyVerifySignature(peerKey, $0, proofInput(transcript, fromListener: !listener) as CFData, proof as CFData, nil)
        }) else {
            throw NSError(domain: "Orbit BLE", code: 2,
                          userInfo: [NSLocalizedDescriptionKey: "peer did not prove possession of its Orbit private key"])
        }
        self.session = nil
        return session
    }
}

private final class EchoStream: NSObject, StreamDelegate {
    private var channel: CBL2CAPChannel?
    private let input: InputStream
    private let output: OutputStream
    private let handshakeReady: () -> Void
    private let received: (UInt8) -> Void
    private let ended: (String) -> Void
    private var handshake: CertificateHandshake
    var authenticatedPeerFingerprint: String? { pairing == nil ? nil : handshake.peerFingerprint }
    private var pairing: Pairing?
    private var messageLength: Int?
    private var pending = Data()
    private var incoming = Data()
    private var closed = false
    private var writingDone: (() -> Void)?
    private var readingPaused = false
    var payloadReceived: ((Data, @escaping () -> Void) -> Void)?

    convenience init(_ channel: CBL2CAPChannel, identity: Identity, listener: Bool,
                     handshakeReady: @escaping () -> Void = {}, received: @escaping (UInt8) -> Void,
                     ended: @escaping (String) -> Void) {
        guard let input = channel.inputStream, let output = channel.outputStream else {
            fail("L2CAP did not provide both streams")
        }
        self.init(input: input, output: output, identity: identity, listener: listener,
                  handshakeReady: handshakeReady, received: received, ended: ended)
        self.channel = channel
    }

    init(input: InputStream, output: OutputStream, identity: Identity, listener: Bool,
         handshakeReady: @escaping () -> Void = {}, received: @escaping (UInt8) -> Void = { _ in },
         ended: @escaping (String) -> Void) {
        self.input = input
        self.output = output
        self.handshakeReady = handshakeReady
        self.received = received
        self.ended = ended
        handshake = CertificateHandshake(identity: identity, listener: listener)
    }

    func start() {
        queueHandshake(handshake.hello)
        for stream: Stream in [input, output] {
            stream.delegate = self
            stream.schedule(in: .main, forMode: .default)
            stream.open()
        }
    }

    func close() {
        guard !closed else { return }
        closed = true
        for stream: Stream in [input, output] {
            stream.delegate = nil
            stream.close()
            stream.remove(from: .main, forMode: .default)
        }
    }

    private func queueHandshake(_ message: Data) {
        pending.append(UInt8(message.count >> 8))
        pending.append(UInt8(message.count & 255))
        pending.append(message)
    }

    func send(_ byte: UInt8) {
        do {
            guard let frame = try pairing?.seal(byte) else { throw PairingError.invalidFrame }
            pending.append(frame)
            flush()
        } catch {
            finish("invalid outgoing sequence")
        }
    }

    private var outgoingPayloads: [(Data, () -> Void)] = []

    func sendPayload(_ payload: Data, completion: @escaping () -> Void) {
        guard !closed else { return }
        if payload == Data([relayHealthTag]) {
            let enqueued = now()
            outgoingPayloads.append((payload, {
                let elapsed = (now() - enqueued) * 1000
                let line = String(format: "route probe timing: write-to-stream-ms=%.3f wall-ms=%.3f uptime-ms=%.3f\n",
                                  elapsed, Date().timeIntervalSince1970 * 1000, now() * 1000)
                FileHandle.standardError.write(Data(line.utf8))
                completion()
            }))
        } else {
            outgoingPayloads.append((payload, completion))
        }
        sendNextPayload()
    }

    private func sendNextPayload() {
        guard !closed, writingDone == nil, !outgoingPayloads.isEmpty else { return }
        let (payload, completion) = outgoingPayloads.removeFirst()
        do {
            guard let record = try pairing?.sealPayload(payload) else { throw PairingError.invalidFrame }
            queueHandshake(record)
            writingDone = completion
            flush()
        } catch {
            finish("could not send encrypted Orbit data")
        }
    }

    private func flush() {
        while !closed && !pending.isEmpty && output.hasSpaceAvailable {
            let written = pending.withUnsafeBytes { bytes in
                output.write(bytes.bindMemory(to: UInt8.self).baseAddress!, maxLength: bytes.count)
            }
            guard written > 0 else {
                if written < 0 { finish(output.streamError?.localizedDescription ?? "write failed") }
                return
            }
            pending.removeFirst(written)
        }
        if !closed && pending.isEmpty, let completion = writingDone {
            writingDone = nil
            completion()
            sendNextPayload()
        }
    }

    func finish(_ reason: String) {
        close()
        ended(reason)
    }

    func stream(_ stream: Stream, handle event: Stream.Event) {
        guard !closed else { return }
        if event.contains(.errorOccurred) || event.contains(.endEncountered) {
            finish(stream.streamError?.localizedDescription ?? "channel ended")
            return
        }
        if event.contains(.hasSpaceAvailable) { flush() }
        if event.contains(.hasBytesAvailable) { readAvailable() }
    }

    private func readAvailable() {
        var bytes = [UInt8](repeating: 0, count: 4096)
        while !closed && !readingPaused && input.hasBytesAvailable {
            let length = pairing != nil && !bridgeMode ? frameSize : (messageLength ?? 2)
            let count = input.read(&bytes, maxLength: length - incoming.count)
            guard count > 0 else {
                if count < 0 { finish(input.streamError?.localizedDescription ?? "read failed") }
                return
            }
            incoming.append(contentsOf: bytes.prefix(count))
            guard incoming.count == length else { continue }
            let frame = incoming
            incoming.removeAll(keepingCapacity: true)
            do {
                if !bridgeMode, let sequence = try pairing?.open(frame) {
                    received(sequence)
                } else if messageLength == nil {
                    let length = frame.reduce(0) { ($0 << 8) | Int($1) }
                    guard (1...4096).contains(length) else { throw PairingError.invalidFrame }
                    messageLength = length
                } else {
                    messageLength = nil
                    if bridgeMode, let payload = try pairing?.openPayload(frame) {
                        guard let payloadReceived else { throw PairingError.invalidFrame }
                        if payload == Data([relayHealthTag]) {
                            let line = String(format: "route probe timing: received wall-ms=%.3f uptime-ms=%.3f\n",
                                              Date().timeIntervalSince1970 * 1000, now() * 1000)
                            FileHandle.standardError.write(Data(line.utf8))
                        }
                        readingPaused = true
                        payloadReceived(payload) { [weak self] in
                            self?.readingPaused = false
                            self?.readAvailable()
                        }
                    } else if handshake.hasPeerHello {
                        let verified = try handshake.acceptProof(frame)
                        if let fingerprint = handshake.peerFingerprint, !handshake.identity.trusted.contains(fingerprint) {
                            let name = Data(handshake.peerName.utf8.prefix(256)).base64EncodedString()
                            FileHandle.standardOutput.write(Data("Orbit BLE trust request: \(fingerprint) name=\(name)\n".utf8))
                            // Leave the transport open for the other side to verify our proof.
                            readingPaused = true
                            return
                        }
                        pairing = verified
                        handshakeReady()
                    } else {
                        let proof = try handshake.acceptHello(frame)
                        queueHandshake(proof)
                        flush()
                    }
                }
            } catch {
                finish("secure exchange rejected: \(error.localizedDescription)")
            }
        }
    }
}

private final class TCPRelay {
    private let connection: NWConnection
    private weak var stream: EchoStream?
    private var healthTimer: Timer?
    private var healthStarted: TimeInterval?
    private var healthSamples: [Int64] = []
    private let initiatesProbes: Bool
    private var requestedMeasurement: (([Int64]) -> Void)?
    private var discardHealthReply = false
    private var sent = 0
    private var received = 0

    init(connection: NWConnection, stream: EchoStream, initiatesProbes: Bool = false) {
        self.connection = connection
        self.stream = stream
        self.initiatesProbes = initiatesProbes
    }

    func start() {
        stream?.payloadReceived = { [weak self] payload, resume in
            guard let self else { return }
            if payload == Data([relayHealthTag]) {
                if !self.initiatesProbes {
                    self.stream?.sendPayload(payload, completion: resume)
                } else {
                    self.acceptHealthReply()
                    resume()
                }
                return
            }
            guard payload.first == relayDataTag, payload.count > 1 else {
                self.stream?.finish("invalid relay data record")
                return
            }
            let data = Data(payload.dropFirst())
            self.received += data.count
            self.connection.send(content: data, completion: .contentProcessed { [weak self] error in
                if let error {
                    self?.stream?.finish("local TCP send: \(error)")
                } else {
                    resume()
                }
            })
        }
        connection.stateUpdateHandler = { [weak self] state in
            switch state {
            case .ready:
                print("Local TCP connection ready; relaying authenticated BLE traffic.")
                self?.readTCP()
            case .failed(let error):
                self?.stream?.finish("local TCP connection: \(error)")
            case .waiting(let error):
                self?.stream?.finish("local TCP unavailable: \(error)")
            default:
                break
            }
        }
        connection.start(queue: .main)
    }

    func stop() {
        healthTimer?.invalidate()
        connection.stateUpdateHandler = nil
        connection.cancel()
        print("Relay totals: TCP to BLE \(sent) bytes; BLE to TCP \(received) bytes.")
    }

    func measureHealth(_ completion: @escaping ([Int64]) -> Void) {
        requestedMeasurement = completion
        healthSamples.removeAll(keepingCapacity: true)
        if healthStarted != nil {
            discardHealthReply = true
            return
        }
        sendHealthProbe()
    }

    private func sendHealthProbe() {
        healthStarted = now()
        healthTimer?.invalidate()
        healthTimer = Timer.scheduledTimer(withTimeInterval: 5, repeats: false) { [weak self] _ in
            self?.stream?.finish("BLE relay health probe timed out")
        }
        stream?.sendPayload(Data([relayHealthTag]), completion: {})
    }

    private func acceptHealthReply() {
        guard let healthStarted else { return }
        self.healthStarted = nil
        if discardHealthReply {
            discardHealthReply = false
            sendHealthProbe()
            return
        }
        healthSamples.append(Int64((now() - healthStarted) * 1_000_000_000))
        if healthSamples.count == relayProbeCount {
            healthTimer?.invalidate()
            let requested = requestedMeasurement
            requestedMeasurement = nil
            requested?(healthSamples)
        } else {
            sendHealthProbe()
        }
    }

    private func readTCP() {
        connection.receive(minimumIncompleteLength: 1, maximumLength: maxPayload - 1) { [weak self] data, _, eof, error in
            guard let self else { return }
            if let error {
                self.stream?.finish("local TCP receive: \(error)")
                return
            }
            if let data, !data.isEmpty {
                self.sent += data.count
                self.stream?.sendPayload(Data([relayDataTag]) + data) { [weak self] in
                    if eof {
                        self?.stream?.finish("local TCP closed")
                    } else {
                        self?.readTCP()
                    }
                }
            } else if eof {
                self.stream?.finish("local TCP closed")
            } else {
                self.readTCP()
            }
        }
    }
}

private final class Listener: NSObject, CBPeripheralManagerDelegate {
    private let identity: Identity
    private var psmBytes = Data()
    private var manager: CBPeripheralManager!
    private var stream: EchoStream?
    private var relay: TCPRelay?

    init(identity: Identity) {
        self.identity = identity
    }

    func start() {
        manager = CBPeripheralManager(delegate: self, queue: nil)
    }

    func peripheralManagerDidUpdateState(_ peripheral: CBPeripheralManager) {
        print("Bluetooth state: \(peripheral.state.rawValue)")
        if peripheral.state == .poweredOn { peripheral.publishL2CAPChannel(withEncryption: false) }
        if peripheral.state == .unsupported {
            fail("Bluetooth LE is not supported")
        }
        if [.unauthorized, .poweredOff].contains(peripheral.state) {
            if !bridgeMode { fail("turn on Bluetooth and allow access in Privacy & Security → Bluetooth") }
            FileHandle.standardError.write(Data("Waiting for Bluetooth access and power.\n".utf8))
        }
    }

    func peripheralManager(_ peripheral: CBPeripheralManager, didPublishL2CAPChannel psm: CBL2CAPPSM, error: Error?) {
        if let error { fail(error.localizedDescription) }
        let service = CBMutableService(type: serviceID, primary: true)
        psmBytes = Data([UInt8(psm >> 8), UInt8(psm & 0xff)])
        service.characteristics = [CBMutableCharacteristic(type: psmID, properties: .read, value: nil, permissions: .readable)]
        print("Published L2CAP PSM \(psm); Orbit certificate authentication is required.")
        peripheral.add(service)
    }

    func peripheralManager(_ peripheral: CBPeripheralManager, didReceiveRead request: CBATTRequest) {
        guard request.characteristic.uuid == psmID else {
            peripheral.respond(to: request, withResult: .attributeNotFound)
            return
        }
        guard request.offset <= psmBytes.count else {
            peripheral.respond(to: request, withResult: .invalidOffset)
            return
        }
        request.value = Data(psmBytes.dropFirst(request.offset))
        peripheral.respond(to: request, withResult: .success)
        print("Peer read the L2CAP PSM.")
    }

    func peripheralManager(_ peripheral: CBPeripheralManager, didAdd service: CBService, error: Error?) {
        if let error { fail(error.localizedDescription) }
        peripheral.startAdvertising([
            CBAdvertisementDataLocalNameKey: beaconName,
            CBAdvertisementDataServiceUUIDsKey: [serviceID]
        ])
    }

    func peripheralManagerDidStartAdvertising(_ peripheral: CBPeripheralManager, error: Error?) {
        if let error { fail(error.localizedDescription) }
        guard peripheral.isAdvertising else { fail("Core Bluetooth did not start advertising") }
        print("Listening over BLE as \(beaconName); start the client on the other Mac.")
    }

    func peripheralManager(_ peripheral: CBPeripheralManager, didOpen channel: CBL2CAPChannel?, error: Error?) {
        guard let channel, error == nil else {
            print("Channel open failed: \(describe(error))")
            return
        }
        if stream != nil && bridgeMode {
            channel.inputStream.close()
            channel.outputStream.close()
            return
        }
        stream?.close()
        relay?.stop()
        relay = nil
        stream = EchoStream(channel, identity: identity, listener: true, handshakeReady: { [weak self] in
            guard bridgeMode, let self, let stream = self.stream else { return }
            if let central = channel.peer as? CBCentral {
                peripheral.setDesiredConnectionLatency(.low, for: central)
                FileHandle.standardError.write(Data("requested low BLE connection latency for authenticated Orbit peer\n".utf8))
            }
            print("Peer authenticated; waiting for the remote Orbit client.")
            stream.payloadReceived = { [weak self, weak stream] payload, resume in
                guard let self, let stream else { return }
                if payload == Data([relayHealthTag]) ||
                   (0..<relayProbeCount).contains(where: { payload == relayProbeFrame($0) }) {
                    stream.sendPayload(payload, completion: resume)
                    return
                }
                guard payload == startRelay else {
                    stream.finish("invalid relay start record")
                    return
                }
                let connection = NWConnection(host: "127.0.0.1", port: serverPort, using: .tcp)
                self.relay = TCPRelay(connection: connection, stream: stream)
                self.relay?.start()
                resume()
            }
        }, received: { [weak self] byte in
            if byte == 0 { print("Peer authenticated with its trusted Orbit certificate.") }
            self?.stream?.send(byte)
        }, ended: { [weak self] reason in
            print("Disconnected: \(reason)")
            self?.relay?.stop()
            self?.relay = nil
            self?.stream = nil
        })
        stream?.start()
        print("L2CAP channel opened; authenticating paired peer.")
    }
}

private final class Client: NSObject, CBCentralManagerDelegate, CBPeripheralDelegate {
    private let identity: Identity
    private var relayPSM: CBL2CAPPSM?
    private var proximityTimer: Timer?
    private var proximityNearby = false
    private var proximitySamples: [Int] = []
    private var previousRSSI: Int?

    private var loopback: NWListener?
    private var standbyProbeID: UInt64?
    private var standbyProbeTimeout: Timer?
    private var standbyProbeInput = Data()

    private var relay: TCPRelay?
    private var manager: CBCentralManager!
    private var peer: CBPeripheral?
    private var stream: EchoStream?
    private var samples: [Double] = []
    private var reconnects: [Double] = []
    private var round = 1
    private var sentAt: TimeInterval?
    private var disconnectAt: TimeInterval?
    private var expectedDisconnect = false
    private var firstRoundReady = false
    private var deadline: Timer?
    private var fallbackScan: Timer?
    private var unnamedPeers = Set<UUID>()

    init(identity: Identity) {
        self.identity = identity
    }

    func start() {
        manager = CBCentralManager(delegate: self, queue: nil)
        if !bridgeMode { timeout(10, "Bluetooth manager did not become ready") }
    }

    private func timeout(_ interval: TimeInterval, _ reason: String) {
        deadline?.invalidate()
        deadline = Timer.scheduledTimer(withTimeInterval: interval, repeats: false) { _ in recoverable(reason) }
    }

    func centralManagerDidUpdateState(_ central: CBCentralManager) {
        print("Bluetooth state: \(central.state.rawValue)")
        if central.state == .poweredOn {
            print("Scanning for the probe service UUID.")
            timeout(60, "no matching BLE advertisement received")
            central.scanForPeripherals(withServices: [serviceID])
            fallbackScan = Timer.scheduledTimer(withTimeInterval: 8, repeats: false) { [weak self] _ in
                guard let self, self.peer == nil else { return }
                print("Trying an unfiltered scan for advertisement name \(beaconName).")
                central.stopScan()
                central.scanForPeripherals(withServices: nil)
                self.deadline?.invalidate()
                self.deadline = Timer.scheduledTimer(withTimeInterval: 50, repeats: false) { [weak self] _ in
                    recoverable("no probe advertisement received; unfiltered scan saw \(self?.unnamedPeers.count ?? 0) other devices")
                }
            }
        }
        if central.state == .unsupported { fail("Bluetooth LE is not supported") }
        if [.unauthorized, .poweredOff].contains(central.state) {
            if !bridgeMode { fail("turn on Bluetooth and allow access in Privacy & Security → Bluetooth") }
            deadline?.invalidate()
            fallbackScan?.invalidate()
            FileHandle.standardError.write(Data("Waiting for Bluetooth access and power.\n".utf8))
        }
    }

    func centralManager(_ central: CBCentralManager, didDiscover peripheral: CBPeripheral,
                        advertisementData: [String: Any], rssi RSSI: NSNumber) {
        guard peer == nil else { return }
        let services = advertisementData[CBAdvertisementDataServiceUUIDsKey] as? [CBUUID] ?? []
        let overflow = advertisementData[CBAdvertisementDataOverflowServiceUUIDsKey] as? [CBUUID] ?? []
        let name = advertisementData[CBAdvertisementDataLocalNameKey] as? String
        guard services.contains(serviceID) || overflow.contains(serviceID) || name == beaconName || fallbackScan?.isValid == true else {
            if unnamedPeers.insert(peripheral.identifier).inserted && unnamedPeers.count == 1 {
                print("Unfiltered scan is receiving advertisements from other devices.")
            }
            return
        }
        fallbackScan?.invalidate()
        timeout(45, "peer found, but BLE connection or GATT discovery did not complete")
        central.stopScan()
        peer = peripheral
        peripheral.delegate = self
        print("Found BLE peer; RSSI \(RSSI) dBm.")
        central.connect(peripheral)
    }

    func centralManager(_ central: CBCentralManager, didConnect peripheral: CBPeripheral) {
        print("BLE connected; discovering the probe service.")
        peripheral.discoverServices([serviceID])
    }

    func centralManager(_ central: CBCentralManager, didFailToConnect peripheral: CBPeripheral, error: Error?) {
        recoverable("BLE connect failed: \(error?.localizedDescription ?? "unknown error")")
    }

    func centralManager(_ central: CBCentralManager, didDisconnectPeripheral peripheral: CBPeripheral, error: Error?) {
        guard expectedDisconnect else { recoverable("unexpected disconnect: \(error?.localizedDescription ?? "peer disconnected")") }
        expectedDisconnect = false
        central.connect(peripheral)
    }

    func peripheral(_ peripheral: CBPeripheral, didDiscoverServices error: Error?) {
        guard error == nil, let service = peripheral.services?.first(where: { $0.uuid == serviceID }) else {
            recoverable("BLE service discovery failed: \(error?.localizedDescription ?? "service missing")")
        }
        peripheral.discoverCharacteristics([psmID], for: service)
    }

    func peripheral(_ peripheral: CBPeripheral, didDiscoverCharacteristicsFor service: CBService, error: Error?) {
        guard error == nil, let characteristic = service.characteristics?.first(where: { $0.uuid == psmID }) else {
            recoverable("PSM characteristic discovery failed: \(error?.localizedDescription ?? "characteristic missing")")
        }
        print("Reading PSM.")
        peripheral.readValue(for: characteristic)
    }

    func peripheral(_ peripheral: CBPeripheral, didUpdateValueFor characteristic: CBCharacteristic, error: Error?) {
        guard error == nil, let value = characteristic.value, value.count == 2 else {
            recoverable("invalid PSM: \(describe(error) + " (expected two bytes)")")
        }
        let psm = value.reduce(UInt16(0)) { ($0 << 8) | UInt16($1) }
        if disconnectAt == nil { timeout(45, "waiting for L2CAP channel") }
        relayPSM = psm
        print("Opening L2CAP channel on PSM \(psm).")
        peripheral.openL2CAPChannel(psm)
    }

    func peripheral(_ peripheral: CBPeripheral, didOpen channel: CBL2CAPChannel?, error: Error?) {
        guard let channel, error == nil else { recoverable("L2CAP open failed: \(describe(error))") }
        stream = EchoStream(channel, identity: identity, listener: false, handshakeReady: { [weak self] in self?.beginAuthenticatedSession() },
                            received: { [weak self] in self?.receive($0) }, ended: { [weak self] reason in
            self?.relay?.stop()
            if reason.hasPrefix("secure exchange rejected:") {
                fail("L2CAP session ended: \(reason)")
            }
            if let self, self.proximityTimer != nil, let peer = self.peer,
               let psm = self.relayPSM, peer.state == .connected {
                self.relay = nil
                self.loopback?.cancel()
                self.loopback = nil
                self.standbyProbeID = nil
                self.standbyProbeTimeout?.invalidate()
                self.stream = nil
                FileHandle.standardOutput.write(Data("Orbit BLE candidate: unavailable\n".utf8))
                self.timeout(5, "waiting for replacement BLE channel")
                DispatchQueue.main.asyncAfter(deadline: .now() + 0.25) { [weak peer] in
                    peer?.openL2CAPChannel(psm)
                }
                return
            }
            recoverable("L2CAP session ended: \(reason)")
        })
        samples.removeAll(keepingCapacity: true)
        firstRoundReady = false
        if disconnectAt == nil && ProcessInfo.processInfo.environment["ORBIT_BLE_PAIRING"] != "1" {
            timeout(5, "channel opened but first echo timed out")
        } else if ProcessInfo.processInfo.environment["ORBIT_BLE_PAIRING"] == "1" {
            deadline?.invalidate()
        }
        if !bridgeMode { print("Round \(round)/\(rounds): testing \(sampleCount) round trips.") }
        stream?.start()
    }

    private func beginAuthenticatedSession() {
        guard bridgeMode, let stream else {
            ping()
            return
        }
        timeout(5, "authenticated relay probe did not finish")
        stream.payloadReceived = { [weak self, weak stream] payload, resume in
            guard let self, let stream, let sentAt = self.sentAt,
                  payload == relayProbeFrame(self.samples.count) else {
                stream?.finish("invalid relay probe echo")
                return
            }
            self.samples.append((now() - sentAt) * 1000)
            self.sentAt = nil
            if self.samples.count == relayProbeCount {
                stream.payloadReceived = nil
                self.startLoopbackRelay(stream)
            } else {
                self.sendRelayProbe(stream)
            }
            resume()
        }
        sendRelayProbe(stream)
    }

    private func sendRelayProbe(_ stream: EchoStream) {
        sentAt = now()
        stream.sendPayload(relayProbeFrame(samples.count), completion: {})
    }

    private func publishProximity(_ nearby: Bool) {
        guard proximityNearby != nearby else { return }
        proximityNearby = nearby
        proximitySamples.removeAll(keepingCapacity: true)
        let notice = "Orbit BLE proximity: " + (nearby ? "near" : "far") + "\n"
        FileHandle.standardOutput.write(Data(notice.utf8))
    }

    func peripheral(_ peripheral: CBPeripheral, didReadRSSI rssi: NSNumber, error: Error?) {
        guard proximityTimer != nil, peripheral === peer, error == nil, rssi.intValue < 0 else { return }
        let signal = rssi.intValue
        let weakening = previousRSSI.map { max(0, $0 - signal) } ?? 0
        previousRSSI = signal
        let disconnectThreshold = -75
        let reconnectThreshold = -70
        let threshold = proximityNearby ? disconnectThreshold : reconnectThreshold
        let crossesThreshold = proximityNearby ? signal <= threshold : signal >= threshold
        proximitySamples.append(signal)
        if proximitySamples.count > 5 {
            proximitySamples.removeFirst()
        }
        let confirmations = proximitySamples.filter { proximityNearby ? $0 <= threshold : $0 >= threshold }.count
        let sampleCount = proximitySamples.count
        let sortedSamples = proximitySamples.sorted()
        let median = sortedSamples[sampleCount / 2]
        let stateChanged = sampleCount == 5 && confirmations >= 3
        if stateChanged {
            publishProximity(!proximityNearby)
        }

        let distanceFromThreshold = proximityNearby
            ? min(signal, median) - disconnectThreshold
            : reconnectThreshold - max(signal, median)
        let approachTrend = proximityNearby ? weakening : 0
        let adjustedDistance = max(0, distanceFromThreshold - approachTrend)
        let needsConfirmation = !stateChanged && (crossesThreshold || confirmations >= 2)
        let interval = needsConfirmation ? 1.0 : min(8.0, 1.0 + Double(adjustedDistance) * 7.0 / 15.0)
        let note = String(
            format: "proximity sample: rssi=%d dBm state=%@ confirmations=%d/%d threshold=%d next=%.2fs\n",
            signal, proximityNearby ? "near" : "far", confirmations, sampleCount, threshold, interval
        )
        FileHandle.standardError.write(Data(note.utf8))
        proximityTimer?.invalidate()
        proximityTimer = Timer.scheduledTimer(withTimeInterval: interval, repeats: false) { [weak self] _ in
            self?.requestProximityRSSI()
        }
    }

    private func requestProximityRSSI() {
        proximityTimer?.invalidate()
        proximityTimer = Timer.scheduledTimer(withTimeInterval: 4, repeats: false) { [weak self] _ in
            guard let self else { return }
            self.proximitySamples.removeAll(keepingCapacity: true)
            self.previousRSSI = nil
            FileHandle.standardError.write(Data("proximity sample: RSSI request timed out\n".utf8))
            self.publishProximity(false)
            self.requestProximityRSSI()
        }
        peer?.readRSSI()
    }

    private func receiveProbeCommands(_ data: Data) {
        standbyProbeInput.append(data)
        while let newline = standbyProbeInput.firstIndex(of: 10) {
            let line = String(decoding: standbyProbeInput[..<newline], as: UTF8.self)
            standbyProbeInput.removeSubrange(...newline)
            guard let request = UInt64(line) else { continue }
            measureRoute(request)
        }
        if standbyProbeInput.count > 64 { standbyProbeInput.removeAll() }
    }

    private func measureRoute(_ request: UInt64) {
        guard let stream, loopback != nil else { return }
        if let relay {
            relay.measureHealth { [weak self] rtt in self?.publishProbeResult(request, rtt) }
            return
        }
        guard standbyProbeID == nil else { return }
        standbyProbeID = request
        standbyProbeTimeout = Timer.scheduledTimer(withTimeInterval: 5, repeats: false) { [weak stream] _ in
            stream?.finish("standby BLE route probe timed out")
        }
        var results: [Int64] = []
        var sent = now()
        stream.payloadReceived = { [weak self, weak stream] payload, resume in
            guard let self, let stream, let request = self.standbyProbeID,
                  payload == Data([relayHealthTag]) else {
                stream?.finish("invalid standby probe reply")
                return
            }
            results.append(Int64((now() - sent) * 1_000_000_000))
            if results.count == relayProbeCount {
                self.standbyProbeID = nil
                self.standbyProbeTimeout?.invalidate()
                stream.payloadReceived = nil
                self.publishProbeResult(request, results)
            } else {
                sent = now()
                stream.sendPayload(Data([relayHealthTag]), completion: {})
            }
            resume()
        }
        stream.sendPayload(Data([relayHealthTag]), completion: {})
    }

    private func publishProbeResult(_ request: UInt64, _ samples: [Int64]) {
        let sorted = samples.sorted()
        let median = sorted[sorted.count / 2]
        let jitter = sorted[sorted.count - 1] - sorted[0]
        FileHandle.standardOutput.write(Data(
            "Orbit BLE probe: id=\(request) median-rtt-ns=\(median) jitter-ns=\(jitter) worst-rtt-ns=\(sorted[sorted.count - 1])\n".utf8
        ))
    }

    private func publishRouteSample(_ ns: Int64, fingerprint: String) {
        let notice = "Orbit BLE candidate: port=\(relayPort.rawValue) worst-rtt-ns=\(ns) fingerprint=\(fingerprint)\n"
        FileHandle.standardOutput.write(Data(notice.utf8))
    }

    private func startLoopbackRelay(_ stream: EchoStream) {
        guard let fingerprint = stream.authenticatedPeerFingerprint else {
            stream.finish("missing authenticated peer fingerprint")
            return
        }
        deadline?.invalidate()
        let worstRttNs = relayWorstRTT(samples.map { Int64($0 * 1_000_000) })
        print("Peer authenticated; Bluetooth tunnel is ready.")
        let parameters = NWParameters.tcp
        parameters.requiredLocalEndpoint = .hostPort(host: "127.0.0.1", port: relayPort)
        let listener: NWListener
        do {
            listener = try NWListener(using: parameters)
        } catch {
            fail("unable to start loopback relay: \(error)")
        }
        listener.stateUpdateHandler = { [weak self] state in
            switch state {
            case .ready:
                self?.publishRouteSample(worstRttNs, fingerprint: fingerprint)
                print("Listening on 127.0.0.1:\(relayPort.rawValue); connect the local Orbit client now.")
            case .failed(let error):
                recoverable("local TCP listener: \(error)")
            default:
                break
            }
        }
        listener.newConnectionHandler = { [weak self, weak stream] connection in
            guard let self, let stream, self.relay == nil, self.standbyProbeID == nil else {
                connection.cancel()
                return
            }
            print("Local Orbit client connected; starting relay over the ready BLE channel.")
            self.relay = TCPRelay(connection: connection, stream: stream, initiatesProbes: true)
            stream.sendPayload(startRelay) { [weak self] in self?.relay?.start() }
        }
        loopback = listener
        listener.start(queue: .main)
        if ProcessInfo.processInfo.environment["ORBIT_BLE_ROUTE_PROBES"] == "1" {
            FileHandle.standardInput.readabilityHandler = { [weak self] handle in
                let data = handle.availableData
                if data.isEmpty {
                    handle.readabilityHandler = nil
                    return
                }
                DispatchQueue.main.async { self?.receiveProbeCommands(data) }
            }
        }
        if proximityTimer == nil && ProcessInfo.processInfo.environment["ORBIT_BLE_PROXIMITY"] == "1" {
            requestProximityRSSI()
        }
    }

    private func ping() {
        if firstRoundReady { timeout(5, "no echo received within 5 seconds") }
        sentAt = now()
        stream?.send(UInt8(samples.count))
    }

    private func receive(_ byte: UInt8) {
        let receivedAt = now()
        guard let sentAt, byte == UInt8(samples.count) else { fail("unexpected echo") }
        self.sentAt = nil
        if let disconnectAt {
            let elapsed = (receivedAt - disconnectAt) * 1000
            reconnects.append(elapsed)
            print(String(format: "Reconnect to first echo: %.2f ms", elapsed))
            self.disconnectAt = nil
        }
        if !firstRoundReady {
            firstRoundReady = true
            print("Peer authenticated; encrypted echo received.")
        }
        samples.append((receivedAt - sentAt) * 1000)
        if samples.count < sampleCount {
            Timer.scheduledTimer(withTimeInterval: 0.01, repeats: false) { [weak self] _ in self?.ping() }
            return
        }

        print("RTT round \(round), n=\(samples.count): \(summary(samples))")
        if round == rounds {
            print("Done; reconnect times (ms): \(reconnects.map { String(format: "%.2f", $0) }.joined(separator: ", "))")
            exit(0)
        }
        guard let peer else { fail("missing peer") }
        round += 1
        timeout(30, "reconnect did not reach the first echo within 30 seconds")
        disconnectAt = now()
        expectedDisconnect = true
        stream?.close()
        stream = nil
        manager.cancelPeripheralConnection(peer)
    }
}

private func selfTest() throws {
    let key = SymmetricKey(size: .bits256)
    var client = Pairing(key: key, listener: false)
    var server = Pairing(key: key, listener: true)
    var wrong = Pairing(key: SymmetricKey(size: .bits256), listener: true, challenge: server.challenge)
    wrong.bind(client.challenge)
    client.bind(server.challenge)
    server.bind(client.challenge)

    let first = try client.seal(0)
    var tampered = first
    tampered[12] ^= 1
    func rejected(_ frame: Data, by peer: inout Pairing) {
        do {
            _ = try peer.open(frame)
            fail("self-test accepted a wrong key, altered frame or replay")
        } catch {}
    }
    rejected(first, by: &wrong)
    rejected(tampered, by: &server)
    guard try server.open(first) == 0, try client.open(server.seal(0)) == 0 else { fail("echo mismatch") }
    rejected(first, by: &server)

    var reconnected = Pairing(key: key, listener: true)
    reconnected.bind(client.challenge)
    rejected(first, by: &reconnected)
    print("Authenticated round trip passed; wrong key, tampering, replay and cross-session frame rejected.")
}

// Keep the existing Orbit TLS stream intact across the peer-to-peer transport.
private final class AwdlForwarder {
    private var listeners: [NWListener] = []
    private var sessions: [UUID: [NWConnection]] = [:]

    func listen(port: UInt16, target: String, targetPort: UInt16, incomingAwdl: Bool) throws {
        let parameters = NWParameters.tcp
        parameters.includePeerToPeer = incomingAwdl
        if !incomingAwdl {
            parameters.requiredLocalEndpoint = .hostPort(host: "::1", port: NWEndpoint.Port(rawValue: port)!)
        }
        let listener = try incomingAwdl
            ? NWListener(using: parameters, on: NWEndpoint.Port(rawValue: port)!)
            : NWListener(using: parameters)
        listener.stateUpdateHandler = { state in
            if case .failed(let error) = state { fail("AWDL listener: \(error)") }
            if case .ready = state { print("Orbit AWDL ready: \(port)") }
        }
        listener.newConnectionHandler = { [weak self] incoming in
            guard let self else { incoming.cancel(); return }
            let parameters = NWParameters.tcp
            parameters.includePeerToPeer = !incomingAwdl
            let outgoing = NWConnection(host: NWEndpoint.Host(target),
                                        port: NWEndpoint.Port(rawValue: targetPort)!, using: parameters)
            let key = UUID()
            self.sessions[key] = [incoming, outgoing]
            var finishedDirections = 0
            func close() {
                self.sessions.removeValue(forKey: key)?.forEach {
                    $0.stateUpdateHandler = nil
                    $0.cancel()
                }
            }
            func halfClosed() {
                finishedDirections += 1
                if finishedDirections == 2 { close() }
            }
            var started = false
            let awdl = incomingAwdl ? incoming : outgoing
            for connection in [incoming, outgoing] {
                connection.stateUpdateHandler = { state in
                    switch state {
                    case .ready:
                        if connection === awdl &&
                            !(connection.currentPath?.availableInterfaces.contains { $0.name.hasPrefix("awdl") } ?? false) {
                            close()
                            return
                        }
                        if !started && incoming.state == .ready && outgoing.state == .ready {
                            started = true
                            self.copy(from: incoming, to: outgoing, close: close, halfClosed: halfClosed)
                            self.copy(from: outgoing, to: incoming, close: close, halfClosed: halfClosed)
                        }
                    case .failed, .cancelled: close()
                    default: break
                    }
                }
                connection.start(queue: .main)
            }
            DispatchQueue.main.asyncAfter(deadline: .now() + 5) {
                if !started { close() }
            }
        }
        listeners.append(listener)
        listener.start(queue: .main)
    }

    private func copy(from source: NWConnection, to destination: NWConnection, close: @escaping () -> Void,
                      halfClosed: @escaping () -> Void) {
        source.receive(minimumIncompleteLength: 1, maximumLength: 65536) { data, _, complete, error in
            guard error == nil else { close(); return }
            if data == nil && !complete {
                self.copy(from: source, to: destination, close: close, halfClosed: halfClosed)
                return
            }
            destination.send(content: data, contentContext: complete ? .finalMessage : .defaultMessage,
                             isComplete: complete, completion: .contentProcessed { error in
                if error != nil { close() }
                else if complete { halfClosed() }
                else { self.copy(from: source, to: destination, close: close, halfClosed: halfClosed) }
            })
        }
    }
}

setbuf(stdout, nil)
let arguments = Array(CommandLine.arguments.dropFirst())
if arguments.first == "awdl-listen" || arguments.first == "awdl-connect" {
    let forwarding = AwdlForwarder()
    let server = arguments[0] == "awdl-listen"
    do {
        if server {
            guard arguments.count == 3, let core = UInt16(arguments[1]), core > 0,
                  let control = UInt16(arguments[2]), control > 0 else { fail("Invalid AWDL server ports") }
            try forwarding.listen(port: 24804, target: "::1", targetPort: core, incomingAwdl: true)
            try forwarding.listen(port: 24805, target: "::1", targetPort: control, incomingAwdl: true)
        } else {
            guard arguments.count == 2 else { fail("Missing AWDL endpoint") }
            try forwarding.listen(port: 24822, target: arguments[1], targetPort: 24804, incomingAwdl: false)
            try forwarding.listen(port: 24823, target: arguments[1], targetPort: 24805, incomingAwdl: false)
        }
    } catch { fail("AWDL: \(error)") }
    withExtendedLifetime(forwarding) { RunLoop.main.run() }
    exit(0)
}
if arguments == ["watch-shift"] {
    print("Watching the Mini’s left Shift. Press Ctrl+C to stop.")
    var last: Bool?
    while true {
        let down = CGEventSource.keyState(.combinedSessionState, key: 56)
        let shift = CGEventSource.flagsState(.combinedSessionState).contains(.maskShift)
        let active = down || shift
        if last != active {
            print("\(Date()) \(active ? "SHIFT DOWN" : "SHIFT UP")")
            last = active
        }
        Thread.sleep(forTimeInterval: 0.05)
    }
}
if arguments == ["self-test"] {
    do { try selfTest() } catch { fail("self-test: \(error)") }
    exit(0)
}
if arguments.count == 3 && arguments[0] == "tunnel-test" {
    do {
        let a = try Identity(directory: URL(fileURLWithPath: arguments[1]))
        let b = try Identity(directory: URL(fileURLWithPath: arguments[2]))
        var aIn: InputStream?, bOut: OutputStream?
        var bIn: InputStream?, aOut: OutputStream?
        Stream.getBoundStreams(withBufferSize: 64, inputStream: &aIn, outputStream: &bOut)
        Stream.getBoundStreams(withBufferSize: 64, inputStream: &bIn, outputStream: &aOut)
        guard let aIn, let aOut, let bIn, let bOut else { fail("unable to create test streams") }

        var index = 0
        let payloads = (0..<relayProbeCount).map(relayProbeFrame) + (0..<32).map { n in
            Data((0..<(n == 31 ? 1 : maxPayload)).map { UInt8(truncatingIfNeeded: $0 + n) })
        }
        let stop: (String) -> Void = { fail("tunnel stream: \($0)") }
        var client: EchoStream!
        client = EchoStream(input: aIn, output: aOut, identity: a, listener: false, handshakeReady: {
            client.sendPayload(payloads[0], completion: {})
        }, ended: stop)
        let server = EchoStream(input: bIn, output: bOut, identity: b, listener: true, ended: stop)
        server.payloadReceived = { [weak server] payload, resume in
            server?.sendPayload(payload, completion: resume)
        }
        client.payloadReceived = { payload, resume in
            guard payload == payloads[index] else { fail("stream payload mismatch") }
            index += 1
            if index == payloads.count {
                print("Authenticated stream relayed \(payloads.reduce(0) { $0 + $1.count }) bytes through fragmented buffers.")
                exit(0)
            }
            DispatchQueue.main.async {
                resume()
                client.sendPayload(payloads[index], completion: {})
            }
        }
        Timer.scheduledTimer(withTimeInterval: 10, repeats: false) { _ in fail("stream test timed out") }
        server.start()
        client.start()
        withExtendedLifetime((server, client)) { RunLoop.main.run() }
    } catch {
        fail("stream test: \(error.localizedDescription)")
    }
    exit(0)
}
if arguments.count == 3 && arguments[0] == "certificate-test" {
    do {
        let a = try Identity(directory: URL(fileURLWithPath: arguments[1]))
        let b = try Identity(directory: URL(fileURLWithPath: arguments[2]))
        var client = CertificateHandshake(identity: a, listener: false)
        var server = CertificateHandshake(identity: b, listener: true)
        let clientProof = try client.acceptHello(server.hello)
        var stale = CertificateHandshake(identity: b, listener: true)
        _ = try stale.acceptHello(client.hello)
        do {
            _ = try stale.acceptProof(clientProof)
            fail("prior session proof was accepted")
        } catch {}
        var altered = clientProof
        altered[0] ^= 1
        let serverProof = try server.acceptHello(client.hello)
        do {
            _ = try server.acceptProof(altered)
            fail("altered certificate proof was accepted")
        } catch {}
        var sealed = try client.acceptProof(serverProof)
        var opened = try server.acceptProof(clientProof)
        guard try opened.open(sealed.seal(0)) == 0, try sealed.open(opened.seal(0)) == 0 else { fail("bad echo") }
        print("Mutually pinned certificate proof and encrypted echo passed; tampering and old-session proof rejected.")
    } catch {
        fail("certificate test: \(error.localizedDescription)")
    }
    exit(0)
}
guard arguments.count == 1, ["listen", "probe", "tunnel-listen", "tunnel-probe"].contains(arguments[0]) else {
    print("Usage: orbit-ble-probe listen | probe | tunnel-listen | tunnel-probe | watch-shift | self-test")
    exit(64)
}
let tlsDirectory = FileManager.default.homeDirectoryForCurrentUser.appendingPathComponent("Library/Application Support/Orbit/tls")
private let identity: Identity
do {
    identity = try Identity(directory: tlsDirectory)
} catch {
    fail("cannot load the local Orbit identity from \(tlsDirectory.path): \(error.localizedDescription)")
}
guard !identity.trusted.isEmpty ||
      (bridgeMode && ProcessInfo.processInfo.environment["ORBIT_BLE_PAIRING"] == "1") else {
    fail("no trusted Orbit certificates; connect with Orbit over IP first")
}
print("Loaded local Orbit certificate and \(identity.trusted.count) trusted peer fingerprint(s).")
switch arguments[0] {
case "listen", "tunnel-listen":
    let listener = Listener(identity: identity)
    listener.start()
    withExtendedLifetime(listener) { RunLoop.main.run() }
case "probe", "tunnel-probe":
    let client = Client(identity: identity)
    client.start()
    withExtendedLifetime(client) { RunLoop.main.run() }
default:
    fail("expected listen or probe")
}
