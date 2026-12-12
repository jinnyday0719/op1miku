<p align="center">
  <img src="media/miku-op1.svg" width="128" alt="op1miku">
</p>

<p align="center">
  <a href="https://github.com/jinnyday0719/op1miku/releases/latest"><img src="https://img.shields.io/github/v/release/jinnyday0719/op1miku?label=release&amp;style=flat-square" alt="Latest release"></a>
  <img src="https://img.shields.io/badge/tested%20on-OP--1%20R246%20%C2%B7%20Hundekraft%203.3.1-16877c?style=flat-square" alt="Tested on original OP-1 R246 with Hundekraft 3.3.1">
  <a href="NOTICE"><img src="https://img.shields.io/badge/license-GPL--3.0--or--later-blue?style=flat-square" alt="GPL-3.0-or-later with OP-1 firmware permission"></a>
</p>

<h3 align="center">op1miku is a vocal synth for the original OP-1.</h3>

<p align="center">
  Play the same syllable at different pitches,<br>
  or let each keypress sing the next syllable in a sequence.
</p>

<p align="center">A synth plugin by <a href="https://github.com/jinnyday0719">jinnyday0719</a>.</p>

<p align="center">
  <a href="https://youtu.be/wBHPhQfT75M"><img src="media/demo-4k.jpg" width="720" alt="Watch the op1miku demo on YouTube"></a><br>
  <a href="https://youtu.be/wBHPhQfT75M">Watch the demo on YouTube</a>
</p>

## Installation

1. **Install the plugins.** Download `miku.knl` (the synth) and `mikutx.knl` (the bank transfer tool) from [Releases](https://github.com/jinnyday0719/op1miku/releases/latest). With your OP-1 running Hundekraft, connect it over USB and choose **Connect my OP-1** in the [Hundekraft Workshop](https://hundekraft.github.io/op1-workshop/). Add both files under **Your plugins**, choose **Review changes**, then **Send to OP-1**. Press **T1** on the OP-1 to confirm.
2. **Build your bank.** The release contains the plugins only. Use [Miku Bank Maker](https://github.com/jinnyday0719/op1miku-bank-maker#quick-start) with your own Hatsune Miku V4X VoiceDB to create `MIKU.SCB`.
3. **Transfer the bank.** On the OP-1, press **Shift + COM**, then **T3** for disk mode. Copy `MIKU.SCB` to the top level of the OP-1 drive. Miku TX picks it up automatically. Wait for **miku ready** on the OP-1, then eject the drive from your computer and leave disk mode. [Watch the bank transfer guide on YouTube](https://youtu.be/YSkMgThb3Fc)

**Upgrading from 1.6.0.** Update only `miku.knl`. Miku TX 1.6.0 and existing banks still work. To add か (ka), て (te), と (to) or め (me) in the Dark voice, build a new bank with Miku Bank Maker 1.0.1.

**Replacing a bank.** Build the new `MIKU.SCB` and repeat step 3. After leaving disk mode, load Miku again in the synth slot or turn the OP-1 off and back on to use the new bank.

## Playing

Select **Miku** in a synth slot, wait for the bank to load, then play a key. The preset determines which syllable you hear.

| Mode | What you hear |
| --- | --- |
| Scale | Each key sings its assigned scale syllable. |
| Fixed | Every key sings the same syllable at the pitch you play. |
| Sequence | Each new keypress sings the next syllable in the preset. After the last syllable, the sequence repeats. |
| Random | Each new keypress picks a syllable at random from the preset. |

The presets, voices and pitch ranges available depend on your bank.

**Pitch ranges.** In a C4+C5 preset, the keyboard starts in the C4 range. Use the OP-1 octave keys to go up one octave for C5 and back down for C4. If a preset contains only C4 or only C5, that range is available at the default octave.

## Controls

On the synth page (**T1**), use the four knobs to adjust the sound or change the portrait.

| Knob | Turn | Press |
| :---: | --- | --- |
| 🔵 | Select a preset. With the portrait picker open, switch portraits. | Open or close the portrait picker. |
| 🟢 | Select a voice supported by the current preset. | Return to the preset's first supported voice. |
| ⚪ | Adjust tremolo. | Turn tremolo off. |
| 🟠 | Adjust pitch bend. | Return to the original pitch. |
