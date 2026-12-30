// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>

namespace dsdr::core {

/// Chi vuole una copia del mix audio finale, dal thread DSP.
///
/// Stereo interlacciato L/R a 48 kHz, ±1: lo stesso che va agli altoparlanti.
/// La chiamata non deve bloccare, allocare né tenersi il puntatore.
class AudioMixTap
{
public:
    virtual ~AudioMixTap() = default;
    virtual void feedMix(const float *stereo, std::size_t frames) noexcept = 0;
};

} // namespace dsdr::core
