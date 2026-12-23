#ifndef SVS_COMPUTE_RUNTIME_H
#define SVS_COMPUTE_RUNTIME_H

#include <atomic>
#include <memory>

#include "ComputeCommon.h"

namespace Ort {
struct RunOptions;
}

namespace svsc {
struct TensorView
{
	std::string name;
	uint32_t dtype;
	std::vector<int64_t> dims;
	size_t bytes;
	const void* data;
};

struct OutputStorage;
struct InferenceResult
{
	std::shared_ptr<OutputStorage> storage;
	std::vector<TensorView> outputs;
	Json execution;
};

struct Cancellation
{
	std::atomic<bool> cancelled{false};
	std::shared_ptr<Ort::RunOptions> options;
	void cancel();
};

// One serialized execution lane per backend/device. The caller owns transport and locking.
class ComputeRuntime
{
public:
	ComputeRuntime(const fs::path& directory, std::string backend, std::string device, std::string epoch);
	~ComputeRuntime();
	Json control(const Json& request);
	InferenceResult run(uint64_t session, const std::vector<TensorView>& inputs, Cancellation& cancellation);

private:
	struct State;
	std::unique_ptr<State> m_state;
};
} // namespace svsc
#endif
