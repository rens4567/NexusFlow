#pragma once
#include <vector>

// Ref-counted WASAPI loopback FFT audio spectrum analyzer (no disk/network recording).
void AcquireAudioSpectrum();
void ReleaseAudioSpectrum();
bool IsAudioSpectrumSilent();
void GetAudioSpectrumBands(int count, float loHz, float hiHz, std::vector<float>& outBands);
