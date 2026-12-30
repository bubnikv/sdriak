# Audio NR2: speech probability while the level falls

**Date: 2026-12-30. Status: idea; would change the sound, nobody works on it.**

`G_calculate::SpeechAbsenceEstm()` takes every frame above a minimum level as
speech. The OM-LSA method (I. Cohen) has a third case for a frame whose level
falls: a probability between 0 and 1, from the level relative to the last peak.
No version of this code has it, [upstream](https://github.com/xiaochunxin/OMLSA-MCRA)
included.

It needs the level of the previous frame and a peak that is updated only while
the level rises, both kept between frames. Take the formula and limits from the
paper: this description is from memory and was not checked against it.

Possible gain: less noise as speech fades and between words. Risk: word endings
are cut. Decide with the SNR measurement in `noise_reduction_tests` and by
listening to weak SSB signals.
