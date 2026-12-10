#ifndef LMMS_SVS_WAVEFORM_H
#define LMMS_SVS_WAVEFORM_H
#include <vector>
#include <cstddef>
#include <span>

namespace lmms {
class SampleFrame;
}

namespace lmms::svs {
struct WaveformPeak
{
	float minimum = 0, maximum = 0;
};
class Waveform
{
public:
	void build(const std::vector<float>& stereo);
	void buildSampleFrames(std::span<const SampleFrame> stereo);
	WaveformPeak peak(std::size_t firstFrame, std::size_t endFrame) const;
	std::size_t bytes() const;

private:
	template<typename FrameAt>
	void buildPeaks(std::size_t frames, FrameAt frameAt);

	std::vector<std::vector<WaveformPeak>> m_levels;
};
}
#endif
