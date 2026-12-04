#ifndef LMMS_TRIGGER_WALL_SILENCE_H
#define LMMS_TRIGGER_WALL_SILENCE_H

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>

namespace lmms {

class TriggerWallSilence
{
public:
	using Milliseconds = std::chrono::milliseconds::rep;
	static constexpr double DefaultThresholdDb = -70.0;
	static constexpr int DefaultHoldMs = 1000;

	static Milliseconds nowMs()
	{
		return std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now().time_since_epoch())
			.count();
	}

	static float amplitude() { return s_amplitude.load(std::memory_order_relaxed); }

	void configure(bool enabled, double thresholdDb, int holdMs)
	{
		m_enabled = enabled;
		m_holdMs = holdMs;
		s_amplitude.store(
			enabled ? static_cast<float>(std::pow(10.0, thresholdDb / 20.0)) : 0.0f, std::memory_order_relaxed);
		restart();
	}

	void restart() { m_configuredAt = nowMs(); }

	bool hides(Milliseconds now, Milliseconds triggeredAt, Milliseconds lastAudibleAt) const
	{ return m_enabled && now - std::max({m_configuredAt, triggeredAt, lastAudibleAt}) >= m_holdMs; }

private:
	bool m_enabled = true;
	int m_holdMs = DefaultHoldMs;
	Milliseconds m_configuredAt = 0;
	inline static std::atomic<float> s_amplitude{0.000316227766f};
};

} // namespace lmms

#endif // LMMS_TRIGGER_WALL_SILENCE_H
