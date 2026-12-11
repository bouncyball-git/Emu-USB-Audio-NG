// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// Identify.swift - "Identify (say its name)": which physical box is this row?
//
// BY EAR: the box says its name out of its outputs 1/2 (macOS' `say`), as on
// Windows. A box in an aggregate has no Core Audio device of its own, so it
// says it on ITS PAIR of the aggregate's device (Windows plays it through
// the hub to the member the same way).
//
// BY EYE (owner, 2026-11-30): the 0404's front panel has nothing software can
// light - its LEDs follow the analog inputs, the S/PDIF lock and the soft
// limiter catching peaks - except the MIDI Out activity LED, which lights
// whenever the box sends MIDI. So Identify also sends bursts of SysEx out of
// the box's MIDI port: its MIDI Out LED flashes, no cable needed, nothing
// else on the box touched (MIDI has its own USB interface). The SysEx carries
// the non-commercial ID 0x7D, which gear on the port ignores. Seen on the
// hardware: 0404 (1), 0.3 s lit every second. Not the 0204 (no MIDI), nor a
// 0404 at 176.4 / 192 kHz (it disables MIDI there).

import Foundation
import CoreAudio
import CoreMIDI
import AVFoundation

enum Identify {
    /// A run is going (DevicesPage's identify): read and written on the main
    /// thread only.
    static var running = false

    // ---- by eye: the MIDI Out LED ------------------------------------------

    private static var client = MIDIClientRef()
    private static var port = MIDIPortRef()
    private static let queue = DispatchQueue(label: "emusbk.identify.midi")

    /// The box's MIDI destination: its CoreMIDI device carries the box's hw_
    /// hash as its unique id (macos/midi/emusbk_midi.c), whatever it is called.
    private static func destination(hash: UInt32) -> MIDIEndpointRef? {
        for i in 0..<MIDIGetNumberOfDestinations() {
            let d = MIDIGetDestination(i)
            var e = MIDIEntityRef(), dev = MIDIDeviceRef(), uid: Int32 = 0
            guard MIDIEndpointGetEntity(d, &e) == noErr, MIDIEntityGetDevice(e, &dev) == noErr,
                  MIDIObjectGetIntegerProperty(dev, kMIDIPropertyUniqueID, &uid) == noErr else { continue }
            if UInt32(bitPattern: uid) == hash { return d }
        }
        return nil
    }

    /// A running blink: stopped when the speech it goes with ends.
    final class Blink {
        private let lock = NSLock()
        private var on = true
        var running: Bool { lock.lock(); defer { lock.unlock() }; return on }
        func stop() { lock.lock(); on = false; lock.unlock() }
    }

    /// Flash the box's MIDI Out LED - a burst (~0.3 s lit) every 0.6 s -
    /// until stop(): it blinks exactly while the box speaks (owner,
    /// 2026-11-30). nil when the box has no MIDI port in CoreMIDI.
    static func blink(hash: UInt32) -> Blink? {
        if client == 0 {
            MIDIClientCreate("emusbk identify" as CFString, nil, nil, &client)
            MIDIOutputPortCreate(client, "out" as CFString, &port)
        }
        guard let dest = destination(hash: hash) else { return nil }
        let b = Blink()
        queue.async {
            // ~320 ms of wire time at 31250 baud: a flash the eye catches.
            var sx = [UInt8](repeating: 0, count: 1000)
            sx[0] = 0xF0; sx[1] = 0x7D; sx[sx.count - 1] = 0xF7
            while b.running {
                var buf = [UInt8](repeating: 0, count: 2048)
                buf.withUnsafeMutableBytes { raw in
                    let pl = raw.baseAddress!.assumingMemoryBound(to: MIDIPacketList.self)
                    let pk = MIDIPacketListInit(pl)
                    _ = MIDIPacketListAdd(pl, 2048, pk, 0, sx.count, sx)
                    MIDISend(port, dest, pl)
                }
                // The burst's own 0.32 s on the wire, then dark until the next:
                // a short sleep in steps, so stop() ends it within 50 ms of the
                // speech and no burst is queued after it.
                for _ in 0..<12 { if !b.running { break }; Thread.sleep(forTimeInterval: 0.05) }
            }
        }
        return b
    }

    // ---- by ear on an aggregate member: its pair of the aggregate's device --

    /// Say `text` on channels (2 pair + 1, 2 pair + 2) of Core Audio device
    /// `dev`: the speech rendered to a file, played by an engine whose output
    /// channel map sends its stereo to that pair and silence elsewhere.
    static func say(_ text: String, device dev: AudioObjectID, pair: Int) -> Bool {
        let path = NSTemporaryDirectory() + "emusbk-identify-\(getpid()).wav"
        let p = Process()
        p.executableURL = URL(fileURLWithPath: "/usr/bin/say")
        p.arguments = ["-o", path, "--file-format=WAVE", "--data-format=LEF32@48000", text]
        guard (try? p.run()) != nil else { return false }
        p.waitUntilExit()
        defer { try? FileManager.default.removeItem(atPath: path) }
        guard p.terminationStatus == 0, let file = try? AVAudioFile(forReading: URL(fileURLWithPath: path)),
              let buf = AVAudioPCMBuffer(pcmFormat: file.processingFormat, frameCapacity: AVAudioFrameCount(file.length)),
              (try? file.read(into: buf)) != nil else { return false }

        let engine = AVAudioEngine()
        let player = AVAudioPlayerNode()
        guard let unit = engine.outputNode.audioUnit else { return false }
        var id = dev
        guard AudioUnitSetProperty(unit, kAudioOutputUnitProperty_CurrentDevice, kAudioUnitScope_Global, 0,
                                   &id, UInt32(MemoryLayout<AudioObjectID>.size)) == noErr else { return false }
        // The device's output channels: ours on the member's pair, the rest silent.
        let outCh = Int(engine.outputNode.outputFormat(forBus: 0).channelCount)
        guard 2 * pair + 1 < outCh else { return false }
        var map = [Int32](repeating: -1, count: outCh)
        map[2 * pair] = 0
        map[2 * pair + 1] = 1
        AudioUnitSetProperty(unit, kAudioOutputUnitProperty_ChannelMap, kAudioUnitScope_Output, 0,
                             &map, UInt32(map.count * MemoryLayout<Int32>.size))
        let stereo = AVAudioFormat(standardFormatWithSampleRate: file.processingFormat.sampleRate, channels: 2)!
        engine.attach(player)
        engine.connect(player, to: engine.mainMixerNode, format: file.processingFormat)
        engine.connect(engine.mainMixerNode, to: engine.outputNode, format: stereo)
        guard (try? engine.start()) != nil else { return false }
        let done = DispatchSemaphore(value: 0)
        player.scheduleBuffer(buf) { done.signal() }
        player.play()
        _ = done.wait(timeout: .now() + 15)
        Thread.sleep(forTimeInterval: 0.3)            // the tail out of the device
        engine.stop()
        return true
    }
}
