# Binaural filters of gr.amb.binaural~

`irsOrd1.wav` to `irsOrd8.wav` are spherical harmonic domain filters (ACN channel order, N3D, 48 kHz, 32 bit
float, 256 samples) for Ambisonics orders 1 to 8.

They are derived from the head related impulse responses of subject D1 (Neumann KU 100 dummy head) of the
**SADIE II** database, Copyright 2018 University of York, licensed under the Apache License, Version 2.0 (see
`LICENSE-Apache-2.0.txt`):

> C. Armstrong, L. Thresh, D. Murphy and G. Kearney, "A Perceptual Evaluation of Individual and Non-Individual
> HRTFs: A Case Study of the SADIE II Database", Applied Sciences 8(11), 2029, 2018.
> https://doi.org/10.3390/app8112029

**Changes made to the original data:** the responses were converted to the spherical harmonic domain with a
magnitude least squares fit (C. Schörkhuber, M. Zaunschirm and R. Höldrich, "Binaural Rendering of Ambisonic
Signals via Magnitude Least Squares", DAGA 2018), with the head made left/right symmetric, the common delay
shortened and the result windowed to 256 samples.

Channel layout: channels with m >= 0 hold the mid filters (added to both ears) and channels with m < 0 the side
filters (added to the left ear, subtracted from the right one).
