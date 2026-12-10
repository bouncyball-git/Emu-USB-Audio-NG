// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// Tips.swift - every control's tooltip, as the Windows panel has them
// (windows/panel/emusbk_settings_page.cpp's AddTooltip calls,
// emusbk_panel_devtab.c's member buttons, emusbk_panel_mixerpage.c's rate,
// buffer-target and recorder tips, emusbk_panel_status.c's), in their words.
// Where the Windows text describes Windows or ASIO, it says what the Mac does
// instead (Core Audio sets each program's buffer; a program on a box takes it
// from the hub; the hub is the emusbk-hubd LaunchDaemon). The Router's cell
// tips are built per cell in C (PanelMatrixCellTip), as Windows builds them.
// Attached to the control AND its label, as on Windows: people hover the
// words as readily as the control.

import Foundation

enum Tip {
    // ---- the device settings page ------------------------------------------

    static let rate = """
        Sample rate.
        How many audio samples per second flow between the device and the programs using it. \
        Pick a rate here to set the device's default. A program that sets the device's rate itself \
        (Audio MIDI Setup, a DAW with a project open) changes it - in that case match the two so \
        they don't fight.

        On External clock (0404) the digital input decides: once the device is locked this shows the \
        input's rate, greyed. Until then, pick the input's rate and press Apply to lock to it - that \
        never changes the rate saved here for Internal.
        """
    static let rateManual = """
        Change the sample rate while the device is streaming.

        The rate is normally greyed once something is using the device, and follows whatever the \
        engine is running at. Tick this to take it back and pick a rate yourself, then Apply.

        The programs on the device are moved to the new rate by Core Audio; most carry on, some \
        stop and restart their audio.

        Only available while the rate is locked, and cleared automatically when streaming stops.
        """
    static let channels = """
        Channel mode (master setting).
        Selects how many audio channels the device offers to programs.
        Important: 4-ch mode is unavailable at 176.4 / 192 kHz - those rates won't appear in the \
        sample rate dropdown when 4-ch is selected. To use 192 kHz, switch to 2 ch first.
        """
    static let aggChannels = """
        An aggregate's channels are its membership: two in and two out per box, in the order of its \
        members. Every member runs as an ordinary stereo device.
        """
    static let clock = """
        Clock source.
        What the device's audio clock is locked to. 'Internal' uses the device's own crystal \
        oscillator; 'External' slaves it to the S/PDIF input, which is how several devices are run \
        from one clock. Only the 0404 has the choice.

        External can only be selected while a signal is actually detected on the digital input, and \
        the driver drops back to Internal if that signal disappears. This is not caution for its own \
        sake: with no valid input the device stops its S/PDIF OUTPUT and will not restart it until it \
        is physically power cycled - no software setting recovers it.

        Works in 2-channel mode as well as 4, since a clock chain passes a clock without passing audio.
        """
    static let aggClock = """
        An aggregate is not a box: its clock is the Clock source item on its row in Devices - the \
        software clock, or hardware sync on its master (every member a 0404, the master's clock on \
        their S/PDIF inputs).
        """
    static func softLimit(_ has: Bool, _ fam: String) -> String {
        """
        Analog soft limiter (0404 only).
        Engages a limiter on the two mic/line preamps to stop hot sources clipping the A/D. One \
        switch covers BOTH inputs - the hardware has no per-channel setting.

        It works on the analog input stage, so it affects what you record and has no effect on \
        playback. When it is catching peaks the SL lamp on the top panel lights.

        The device forgets this when it loses power, so the driver re-applies your choice each time \
        it binds.
        """ + (has ? "" : "\n\nNOT AVAILABLE on the \(fam). Only the 0404 has the analog soft limiter - it is the one "
                        + "model with a device-options extension unit, and the others have no such hardware to switch.")
    }
    static func headphones(_ has: Bool, _ fam: String) -> String {
        """
        Headphone source (0204 only).
        Chooses which pair the headphone jack listens to.

        'Main Out 1/2' mirrors the line outputs - the device's own default. 'Aux 3/4' switches the \
        phones to channels 3 and 4, which is the ONLY way to hear those channels: with Main Out \
        selected they reach no physical output at all.

        Requires 4-channel mode: with only two channels streaming nothing feeds the Aux pair, so the \
        combo greys out and snaps back to Main Out 1/2.
        """ + (has ? "" : "\n\nNOT AVAILABLE on the \(fam). Only the 0204 has a switchable headphone source; on the "
                        + "other models the headphone output always follows the main outputs.")
    }
    static func spdifFormat(_ has: Bool, _ fam: String) -> String {
        """
        S/PDIF output format (0404 only).
        Selects the channel-status bits sent on the digital output: consumer S/PDIF or professional \
        AES/EBU.

        The audio itself is identical - this only changes how the receiving device is told to \
        interpret the stream. Try AES PRO if a professional digital input refuses to lock to S/PDIF.
        """ + (has ? "" : "\n\nNOT AVAILABLE on the \(fam) - it has no S/PDIF output. Only the 0404 carries a digital output.")
    }
    static let autoSync = """
        Auto-sync rate to S/PDIF (0404, External clock only).
        Watches the incoming digital signal and follows its sample rate automatically whenever it changes.

        This matters because the device only locks when its own rate already MATCHES the incoming \
        one. Without auto-sync you can select External, get no lock, and keep running on the internal \
        crystal until you pick the matching rate yourself - choose it in Sample rate and press Apply.

        Following the source never changes your saved sample rate: that is the rate for Internal, and \
        it comes back when you switch to Internal.

        On by default. Greyed on Internal, where there is nothing to sync to.
        """
    static let spdifStatus = """
        Digital input status.
        Shows the sample rate detected on the S/PDIF input and, on External clock, whether the device \
        is locked to it. Polled about four times a second.

        "not locked" means the input runs at a different rate than the device: pick the input's rate \
        in Sample rate and press Apply, or turn on Auto-sync.

        On Internal the device runs on its own crystal and is never locked to the input; the row says \
        only whether the two rates match.
        """
    static let poll = """
        USB poll interval.
        USB 2.0 high-speed transactions happen on a fixed schedule. This is how often the computer \
        sends or receives an audio packet to/from the device. Smaller interval = more, smaller packets \
        per second; larger = fewer, bigger packets.

        0.5 ms (2000 packets/sec, half-size each): the only mode the device offers at 176.4 / 192 kHz, \
        where 1-ms packets would exceed the USB high-speed per-microframe size limit. Slightly tighter \
        feedback tracking at the cost of more CPU wakeups.

        1 ms (1000 packets/sec, full-size each): matches the standard USB 2.0 frame rate; lower CPU \
        overhead. Measured on the 0404: the round trip is 2 ms longer than at 0.5 ms (the latency \
        shown below includes it). Not available at 176.4 / 192 kHz - those rates require 0.5 ms.
        """
    static let urbLabel = """
        USB Request Block pipeline depth.
        A USB Request Block is one chunk of audio handed to the USB stack. Each USB Request Block \
        carries 1 ms of audio. The driver keeps several USB Request Blocks queued so the device never \
        runs out of data while the next one is being prepared.
        """
    static let urb = """
        How many 1 ms USB Request Blocks to keep queued.
        Pipeline depth = N USB Request Blocks * 1 ms. With 8 queued, audio is 8 ms 'in flight' between \
        the programs and the device.
        Lower N = less latency, but the system has less time to recover from scheduling hiccups, so \
        crackling becomes more likely. Higher N = safer but more latency.
        """
    static let request = """
        How much audio each USB request carries (the Mac's own setting).
        Longer requests cost less CPU and add latency: the daemon fills and reads a whole request at once.
        """
    static let bufferLabel = """
        Buffer size, in samples (frames).
        The block the device's engine works in. Choices are URB-aligned to the current rate (multiples \
        of rate / 1000) so the engine pipeline divides cleanly into the buffer - non-aligned values can \
        produce subtle clicks.
        """
    static let buffer = """
        Frames per block.
        Smaller = lower latency, more CPU per second. Bigger = more headroom, higher latency.
        On macOS each program also chooses its own IO buffer size in Core Audio (in its audio \
        preferences); that one is the program's, this one the device's.
        """
    static let force = """
        Offer programs only this buffer size.
        Not on macOS: Core Audio sets each program's buffer size itself, and a driver has no say in \
        it. On Windows this makes the ASIO driver accept only this size.
        """
    static let outLatency = """
        Output latency.
        Total one-way time from when a program writes a sample until it leaves the device: what Core \
        Audio reports - the device's latency, its safety offset and the program's buffer. Programs use \
        it to align playback with recordings and external monitoring.
        """
    static let inLatency = """
        Input latency.
        Total one-way time from when sound enters the device's mic/line input until a program receives \
        that sample: what Core Audio reports - the device's latency, its safety offset and the \
        program's buffer. Programs use it to align recordings.
        """
    static let status = """
        Device state.
        Streaming - a program, the hub or an aggregate is moving audio through it.
        Open - its engines run with nobody on them (they stop after a while).
        Idle - nothing has it open.
        Disconnected - the box is not plugged in (or switched off).
        Not answering - the box is connected but ignores control requests; the hub leaves it alone \
        and tries again every few seconds. Unplugging it or switching it off and on usually clears this.
        """
    static let dropouts = """
        Total USB errors.
        Number of URB-level errors seen since the daemon added the box. A USB error usually means the \
        USB host couldn't service an iso packet on time - audible as a click or dropout. Steady \
        increases indicate a busy CPU, a weak USB port or hub, or a too-small pipeline (URB depth).
        """
    static let ok = """
        Save changes and close.
        If you changed an engine setting and the device is streaming, it restarts with the new \
        settings (programs on it hear a short gap). Saved values persist across restarts.
        """
    static let apply = "Save changes and keep this window open."
    static let cancel = "Close without saving.\nAny changes you made in this dialog are discarded."

    // ---- Devices -------------------------------------------------------------

    // Windows has none on this box; the model's meaning (DeviceLabelsShowOriginal),
    // and the Mac's one more fact: the names reach Core Audio and CoreMIDI too.
    static let showOriginal = """
        Show each box under its own name instead of the one you gave it here.

        Off (default): a box you renamed (right-click, Rename...) appears under that name - in this         panel, in Core Audio (Sound settings, every program's device list) and in CoreMIDI. Boxes         you have not renamed are numbered by model: 0404 (1), 0404 (2)...

        On: every box shows its own numbered name again, everywhere. Your renames are kept, not         deleted, and come back when you clear this.

        Routing, presets and settings never follow the names - they are keyed by the box itself, so         nothing moves or breaks either way.
        """

    // ---- Devices: an aggregate member's buttons ------------------------------

    static let renumber = """
        Number the boxes 1, 2, 3... from top to bottom, in this aggregate's order.

        Arrange the members with the up and down buttons first, so that 0404 (1) is the box you want \
        first - the top of the rack, say. The number is what Core Audio, CoreMIDI, the mixer and this \
        panel call a box, and it stays with the box from then on.

        A box of the same model outside the aggregate that has one of those numbers takes one the \
        members gave up. A box's mixer settings move with it. A program that chose a box by its old \
        name - a DAW's MIDI port, say - finds another box under it.
        """
    static let renumberMixed = """
        Renumbering is for an aggregate of ONE model: each model is numbered on its own, so numbering \
        a 0404 and a 0204 from the top would give both a 1.
        """

    static let makeMaster = """
        Make this device the aggregate's clock master.

        That member is never resampled; the others follow its clock over S/PDIF.

        It stays on the channels it has - nothing is renumbered, so a project using this aggregate \
        keeps every track where it was.
        """
    static let moveUp = """
        Move this device one pair earlier - 5/6 to 3/4, 3/4 to 1/2.

        The member order IS the channel order, so this RENUMBERS the aggregate's channels and a project \
        using this aggregate will find its tracks on different outputs.

        The clock master does not change.
        """
    static let moveDown = """
        Move this device one pair later - 1/2 to 3/4, 3/4 to 5/6.

        The member order IS the channel order, so this RENUMBERS the aggregate's channels and a project \
        using this aggregate will find its tracks on different outputs.

        The clock master does not change.
        """

    // ---- the Mixer page -------------------------------------------------------

    static let busRate = """
        The rate the mixer bus runs at. You set it here, and everything downstream follows it.

        EXCEPT when a device the mix plays to is on EXTERNAL clock: its S/PDIF source owns its rate, so \
        the bus runs at that rate instead - greyed here, the device named on the Status tab. Your \
        setting is kept and comes back when the device returns to Internal. A second device on External \
        at another rate cannot be followed too and is left unrouted.

        MEMBERS (sources ticked into Mixer in) at a different rate are CONVERTED into the bus, so mixing \
        44.1 and 48 kHz sources together works.

        A virtual DESTINATION is the one that must match: if its program runs at another rate it \
        receives silence until it follows, deliberately, so a rate mismatch is obviously wrong rather \
        than subtly wrong.
        """
    static let cushion = """
        How much audio the mixer keeps in hand: INPUT for each source it mixes, OUTPUT for each hardware \
        device it plays to. More is safer against dropouts and adds latency. Hover input or output for \
        the details; Auto suits nearly every rig.
        """
    static let cushionIn = """
        How much audio the mixer keeps in hand from each SOURCE before mixing it - the target shown in \
        the Sources Buffer / target column on the Status tab.

        A source runs on its own clock, so its buffer is always rising and falling. If it dips to empty \
        the mixer has nothing to mix for that instant and puts in silence: the Dropouts count goes up and \
        you hear a tick. Raising this makes that dip harder to reach.

        Added input latency, at 48 kHz:
            256 = 5 ms      512 = 11 ms
            768 = 16 ms    1024 = 21 ms
        Halve those at 96 kHz, quarter at 192 kHz.

        WHEN IT APPLIES: to every source that does not share a clock with the mix. The one exception is \
        a single device playing AND recording at once - there both directions run off one crystal, no \
        buffer is needed, and the Status tab says 'same device, no drift'. Add a second device on either \
        side and this setting is in force for everything.

        Auto = 768 frames (16 ms) at 48 kHz, and tracks the rate so it stays 16 ms at any of them.

        Raise it above Auto if Dropouts climbs on a source, or if its Buffer figure gets close to zero.

        Sources need MORE than sinks: a recording device delivers audio in small bursts that do not line \
        up with the mixer's own timing, so its buffer swings much harder.
        """
    static let cushionOut = """
        How much audio the mixer keeps in hand for each hardware SINK - the target shown in the Sinks \
        Buffer / target column on the Status tab.

        Each device runs on its own crystal, slightly fast or slow against the mix. The mixer corrects \
        for that continuously (the Correction column), and this buffer is the room it has to work in. If \
        it empties, that device drops out.

        Added output latency, at 48 kHz:
            256 = 5 ms      512 = 11 ms
            768 = 16 ms    1024 = 21 ms
        Halve those at 96 kHz, quarter at 192 kHz.

        WHEN IT APPLIES: only when the mix goes to MORE THAN ONE device. With a single device the mixer \
        simply follows that device's clock - the Status tab calls it the master clock - so there is \
        nothing to buffer and this setting does nothing at all.

        Auto = 512 frames (11 ms) at 48 kHz, and tracks the rate so it stays 11 ms at any of them.

        Raise it above Auto only if a sink shows Dropouts. A sink is fed smoothly by the mixer itself and \
        needs less headroom than a source does.
        """
    static let showMix = """
        List only the members assigned to the mix the master strip is showing.

        Switching the master's Mix button then switches the whole rack with it, so you work on one mix \
        at a time instead of scrolling past every source on the bus.

        This changes the VIEW and nothing else. A hidden strip is still mixed into its own mix, still \
        metered, and keeps its fader, balance and mute exactly where you left them.
        """
    static let recArm = """
        Arm - choose the file to record the mix to, and the format (24-bit, or 32-bit float which keeps \
        peaks above 0 dBFS recoverable).

        Press again to unarm and forget the file.
        """
    static let recRecord = """
        Record - start a new take. Each take gets the next number: mix0.wav, mix1.wav, and so on. \
        Existing files are never overwritten.
        """
    static let recPause = "Pause - stop writing but keep the file open. Press again to carry on into the same take."
    static let recStop = """
        Stop - finish the take and close the file. The file stays armed, so the next record starts a new \
        numbered take.
        """

    // ---- the Status page ------------------------------------------------------

    static let load = """
        Measure how long the hub takes to produce one period of audio, and show it as the Load section \
        at the top of this pane.

        OFF BY DEFAULT, and the tick box starts and stops the MEASURING, not just the display. With it \
        clear nothing is timed at all.

        WHAT THE NUMBERS MEAN. Audio arrives in periods. Every period the hub has to pull each source, \
        resample the ones on a different clock, apply the faders and sum them - and be finished before \
        the device asks for the next block, because it will not wait. Load is how long that took against \
        how long it had.

        Mixer - the mixing itself.
        Dest - converting the mix for one device. Only exists with two or more devices; with one, the \
        mix goes straight to the wire and this reads as a dash.
        Total - the two added up.

        READ THE PEAK, NOT THE MEAN. Audio does not fail on average: one period over budget is one gap \
        you hear. A mean of 5% with a peak at 95% is a machine on the edge that looks healthy.

        Under 25% is comfortable. Over 75% is one bad moment from a dropout - raise the URB depth or the \
        buffer targets. LATE means it already happened, and counts how often.

        With several devices the rows run on separate threads, so read Mixer and Dest against their own \
        budgets for dropout risk; Total is then how much CPU a period costs, not a deadline anything has \
        to meet.

        Leaving it on is cheap - about 0.002% of a period, two clock reads. It is off by default because \
        an instrument should run when someone is reading it.
        """
    static let notices = """
        Every notification this panel has shown, newest first, with the full text: a device refused, \
        lost, or opened with a limit, an aggregate's clock changing.

        Notification Center groups and clears these, and Focus hides them altogether - so the panel \
        keeps the last 20 itself, across restarts.
        """
    static let svcStart = """
        The hub service, emusbk-hubd, runs the mixer, the sample-rate conversion, the virtual and \
        aggregate devices, hardware capture and playing the mix to your devices. It has no window: the \
        pane above is its status.

        This panel never runs any of that itself. With the service stopped, nothing goes through the \
        mixer and the emusbk devices are gone from Core Audio.

        It starts by itself when the Mac starts. Start runs it now.
        """
    static let svcRestart = "Stop the hub service and start it again. The mixer, the devices and the hub's routes go silent for a moment."
    static let svcStop = """
        Stop the hub service. The mixer and the hub's routes stay silent until you start it again or \
        restart the Mac.

        A recording in progress is finished and closed first.
        """
    static func pause(_ paused: Bool) -> String {
        paused ? "Resume the live readings in this pane."
               : "Pause the live readings: the text stops changing so a number can be read. The hub and the audio carry on."
    }
}
