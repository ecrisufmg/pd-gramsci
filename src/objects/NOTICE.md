# Third-party origin of code in src/objects and src/core

## gr.spat.fdn.reverb~ (alias gr.fdn.reverb~): src/objects/fdn_reverb_tilde.cpp and src/core/gr_fdn.h

Adapted from the **FdnReverb** of the **IEM Plug-in Suite**:

- Authors: Sebastian Grill and Daniel Rudrich (FeedbackDelayNetwork and FdnReverb); the Walsh-Hadamard transform
  helper of the original is by Jonathan Hadida (not used here: the transform is rewritten).
- Copyright (c) 2017 Institute of Electronic Music and Acoustics (IEM), Graz, https://iem.at
- Source: https://github.com/kronihias/IEMPluginSuite (FdnReverb/Source, resources/FeedbackDelayNetwork.h)
- License: GNU General Public License, version 3 or (at your option) any later version.

What comes from the original: the structure of the network (delay lines of prime-number lengths spread by a room size,
Walsh-Hadamard feedback matrix, per-line high pass and low/high shelving filters whose gain is raised to the power of the
line's delay, the second faster network subtracted to build the tail up, freeze) and the default values of the
parameters. The code is a rewrite for Pd without JUCE (own filter, delay and transform code), with additions: delay
modulation, T60 given as multipliers of the mid band, any number of channels with diffuse Ambisonics weights, and the
T60 model drawn by the object.

`pd-gramsci` is distributed under the GNU General Public License, version 3 or any later version (see [LICENSE](../../LICENSE)).

## gr.shift~: src/objects/pitch_tilde.cpp and src/core/gr_pitch.h

Original code. No source code of other projects was copied or adapted. The set of techniques (which algorithms to
offer and how to name their parameters) was chosen after reading the documentation of the **Pitch Shift Suite**
(SuperCollider UGens by Fellipe Martins (fmiramar), https://github.com/fmiramar/Pitch-Shift-Suite, GPL-3.0-or-later; its algorithm
notes list the engines and the limits of each). Its documentation was read, its sources were not used.

The algorithms themselves are published methods, implemented here from their descriptions:

- Time-domain PSOLA: E. Moulines and F. Charpentier, "Pitch-synchronous waveform processing techniques for
  text-to-speech synthesis using diphones", Speech Communication 9, 1990 (pitch marks, grains two periods long, nearest
  analysis mark for each synthesis mark, normalized and simple overlap-add). The "bounded" synthesis (divide by the
  window sum only where it exceeds 1) is an idea the suite documents as its own choice; here it was written again from
  that description. Pitch tracking: A. de
  Cheveigne and H. Kawahara, "YIN, a fundamental frequency estimator for speech and music", JASA 111, 2002.
- WSOLA (gr.shift~ @mode wsola): W. Verhelst and M. Roelands, "An overlap-add technique based on waveform similarity
  (WSOLA) for high quality time-scale modification of speech", ICASSP 1993, composed with resampling of each grain.
- Phase vocoder that moves the spectral peaks (gr.shift~ @mode pv): J. Laroche and M. Dolson, "New phase-vocoder
  techniques for pitch-shifting, harmonizing and other exotic effects", WASPAA 1999, and "Improved phase vocoder
  time-scale modification of audio", IEEE Trans. Speech and Audio Processing 7(3), 1999 (identity phase locking around
  peaks); the cepstral spectral envelope is the usual real-cepstrum smoothing.
- Granular delay-line shifter (gr.shift~ @mode delay): the classic "pitch shifter by sweeping delays with
  overlapping windowed taps" (J. Dattorro, Effect Design, JAES 2002, among others).

Not taken from the suite (listed in docs/plano-gr-pitch.md for the record): Rubber Band engines (GPL dependency),
Signalsmith Stretch (MIT dependency), the octave-only filterbank and multirate engines, sinusoidal/residual, LP-PSOLA,
FD-PSOLA and the OCEAN family.
