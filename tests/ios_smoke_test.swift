import Foundation
import AVFoundation
import CoreVideo
import WebRTC

// Compile-time API compatibility smoke test matching WPortalIosRtcPlugin.swift.
final class WPortalSmokeAudioDevice: NSObject, RTCAudioDevice {
    var deviceInputSampleRate: Double { 48000.0 }
    var inputIOBufferDuration: TimeInterval { 0.01 }
    var inputNumberOfChannels: Int { 1 }
    var inputLatency: TimeInterval { 0.01 }
    var deviceOutputSampleRate: Double { 48000.0 }
    var outputIOBufferDuration: TimeInterval { 0.01 }
    var outputNumberOfChannels: Int { 1 }
    var outputLatency: TimeInterval { 0.01 }
    var isInitialized: Bool { false }
    var isPlayoutInitialized: Bool { false }
    var isPlaying: Bool { false }
    var isRecordingInitialized: Bool { false }
    var isRecording: Bool { false }

    func initialize(with delegate: RTCAudioDeviceDelegate) -> Bool { true }
    func terminateDevice() -> Bool { true }
    func initializePlayout() -> Bool { true }
    func startPlayout() -> Bool { true }
    func stopPlayout() -> Bool { true }
    func initializeRecording() -> Bool { true }
    func startRecording() -> Bool { true }
    func stopRecording() -> Bool { true }
}

func verifyWPortalWebRTCApi(pixelBuffer: CVPixelBuffer) {
    RTCInitializeSSL()
    let encoderFactory = RTCDefaultVideoEncoderFactory()
    let supported = RTCDefaultVideoEncoderFactory.supportedCodecs()
    if let h264 = supported.first(where: { $0.name == kRTCVideoCodecH264Name }) {
        encoderFactory.preferredCodec = h264
    }
    let decoderFactory = RTCDefaultVideoDecoderFactory()
    let audioDevice = WPortalSmokeAudioDevice()
    let factory = RTCPeerConnectionFactory(
        encoderFactory: encoderFactory,
        decoderFactory: decoderFactory,
        audioDevice: audioDevice
    )
    let rtcBuf = RTCCVPixelBuffer(pixelBuffer: pixelBuffer)
    let frame = RTCVideoFrame(buffer: rtcBuf, rotation: ._0, timeStampNs: 0)
    _ = (factory, frame)
}
