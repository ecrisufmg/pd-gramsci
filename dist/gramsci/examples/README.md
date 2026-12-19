# Examples

Open `index.pd` for a clickable map. Every patch declares the path to the externals (`-path ..`).

## Spatial audio

| Patch | What it shows | Objects |
|---|---|---|
| `granular-spatial.pd` | 3D granular playground: gr.amb.bufgrain~ into ambisonics rotation, binaural decoding and a reverb. | `gr.amb.binaural~`, `gr.amb.bufgrain~`, `gr.amb.fdnreverb~`, `gr.amb.rot~`, `gr.buf~`, `gr.dac~`, `gr.knob` |
| `spat/phys-120.pd` | 120 colliding bodies of gr.spat.phys, each with its own mallet and resonator in a [clone] copy (phys-voice.pd); material, shape, tuning and mallet chosen for all bodies or for the selected one. | `gr.amb.binaural~`, `gr.amb.enc~`, `gr.dac~`, `gr.panel`, `gr.spat.phys` |
| `spat/phys-field.pd` | A force field from a dancer received by OSC (costume of LEDs): the vectors around the centroid push a few bodies of gr.spat.phys on the horizontal plane, each with its own voice in [clone], on eight speakers in a ring; the number of bodies, strength, threshold and mapping are set in the patch. | `gr.amb.binaural~`, `gr.amb.enc~`, `gr.dac~`, `gr.osc.receive`, `gr.osc.route`, `gr.panel`, `gr.spat.phys` |

## Video

| Patch | What it shows | Objects |
|---|---|---|
| `movie/film.pd` | gr.movie~ playing an excerpt of Meow (Marcos Magalhães, 1981): transport bar, speed (also backwards), seek, volume and scaling. | `gr.ctl`, `gr.dac~`, `gr.movie~` |

## Analysis

| Patch | What it shows | Objects |
|---|---|---|
| `sonogram-vibrato.pd` | gr.sonogram~ showing a vibrato. | `gr.sonogram~` |

## Web graphics (p5.js and three.js)

| Patch | What it shows | Objects |
|---|---|---|
| `p5-index.pd` | 20 p5.js sketches with their own synthesis, opened from a menu (patches in p5/). | - |
| `three-index.pd` | 20 three.js scenes with their own synthesis, opened from a menu (patches in three/). | - |

## Other folders

| Folder | Contents |
|---|---|
| `audios/` | CC0 sound files (48 kHz) used by the patches; see audios/files.md for sources and licenses. |
| `params/` | HTML pages for the gr.webview parameter protocol (params-basic, p5-params, three-cube, three-particles). |
| `cue/` | basic.yaml: example cue list. |
| `svg/` | shapes.svg: vector shapes for the SVG loader. |
| `movie/` | bounce.mp4: video test clip with audio; meow_1981_excerpt.mp4: excerpt of a short film (source in movie/files.md). |
| `fonts/` | Font used by the web pages. |
| `p5/, three/` | The sketches, shared scripts and generated patches behind the two index patches. |
