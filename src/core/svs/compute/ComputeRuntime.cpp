#include "ComputeRuntime.h"

#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <type_traits>

#include "ComputeDevice.h"
#include "ComputeFixture.h"
#include "ComputeModelSeed.h"

namespace svsc {
struct OutputStorage
{
	std::vector<Ort::Value> values;
};

void Cancellation::cancel()
{
	cancelled.store(true);
	if (auto active = std::atomic_load(&options)) { active->SetTerminate(); }
}

namespace {
#ifdef ORT_API_MANUAL_INIT
using Module = std::shared_ptr<std::remove_pointer_t<HMODULE>>;

Module loadModule(const fs::path& path)
{
	const auto handle
		= LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
	if (!handle)
	{
		const auto error = GetLastError();
		throw Error(SVSC_UNAVAILABLE,
			"Cannot load compute dependency: " + path.u8string() + " (" + std::to_string(error) + ")");
	}
	Module module(handle, FreeLibrary);
	std::wstring loaded(32768, L'\0');
	const auto length = GetModuleFileNameW(module.get(), loaded.data(), DWORD(loaded.size()));
	if (!length || length >= loaded.size() || !fs::equivalent(path, loaded.substr(0, length)))
	{
		throw Error(SVSC_VERSION_MISMATCH, "Unexpected compute dependency path: " + path.u8string());
	}
	return module;
}

Module acquireOrt(const fs::path& directory)
{
	// Ort::InitApi writes a DLL-wide pointer. Keep one API table for all live contexts.
	static std::mutex mutex;
	static std::weak_ptr<std::remove_pointer_t<HMODULE>> current;
	static fs::path origin;
	std::lock_guard<std::mutex> lock(mutex);
	if (auto module = current.lock())
	{
		if (!fs::equivalent(origin, directory))
		{
			throw Error(SVSC_VERSION_MISMATCH, "Another compute runtime directory is active");
		}
		return module;
	}
	auto module = loadModule(directory / "onnxruntime.dll");
	const auto getBase = reinterpret_cast<decltype(&OrtGetApiBase)>(GetProcAddress(module.get(), "OrtGetApiBase"));
	const auto* base = getBase ? getBase() : nullptr;
	if (!base || std::string(base->GetVersionString()) != "1.23.0" || !base->GetApi(ORT_API_VERSION))
	{
		throw Error(SVSC_VERSION_MISMATCH, "ORT version mismatch");
	}
	Ort::InitApi(base->GetApi(ORT_API_VERSION));
	origin = directory;
	current = module;
	return module;
}
#endif

Json ports(Ort::Session& session, bool input)
{
	Json result = Json::array();
	Ort::AllocatorWithDefaultOptions allocator;
	const auto count = input ? session.GetInputCount() : session.GetOutputCount();
	for (size_t i = 0; i < count; ++i)
	{
		const auto name
			= input ? session.GetInputNameAllocated(i, allocator) : session.GetOutputNameAllocated(i, allocator);
		const auto type = input ? session.GetInputTypeInfo(i) : session.GetOutputTypeInfo(i);
		if (type.GetONNXType() != ONNX_TYPE_TENSOR)
		{
			throw Error(SVSC_INVALID_ARGUMENT, "Non-tensor model interface");
		}
		const auto info = type.GetTensorTypeAndShapeInfo();
		width(uint32_t(info.GetElementType()));
		const auto shape = info.GetShape();
		if (shape.size() > SVSC_MAX_RANK) { throw Error(SVSC_INVALID_ARGUMENT, "Model tensor rank exceeds bound"); }
		std::vector<const char*> symbols(shape.size());
		info.GetSymbolicDimensions(symbols.data(), symbols.size());
		Json names = Json::array();
		for (auto symbol : symbols)
		{
			names.push_back(symbol ? symbol : "");
		}
		result.push_back(
			{{"name", name.get()}, {"dtype", uint32_t(info.GetElementType())}, {"dims", shape}, {"symbols", names}});
	}
	return result;
}

struct ModelSession
{
	fs::path path;
	std::string seedBytes, key;
	std::set<std::string> owners;
	bool releaseWhenUnused = false;
	uint32_t seed = 0;
	bool seedIndependent = false;
	bool started = false;
	uint64_t handle = 0, references = 0, used = 0;
	Ort::Session session{nullptr};
	Json signature, providers = Json::object();
	bool profileActive = false;
	void readModel()
	{
		ModelSeed reader(path, seed);
		seedBytes = reader.read(path);
		seedIndependent = reader.seedIndependent();
	}
	void reset(Ort::Env& env, Device& device, const std::string& backend, const std::string& id)
	{
		if (session && profileActive) { captureProfile(); }
		session = Ort::Session(nullptr);
		Ort::SessionOptions options;
		device.configure(options, backend, id);
		const auto prefix = fs::temp_directory_path() / token();
		options.EnableProfiling(prefix.c_str());
		profileActive = true;
		started = false;
		if (seedBytes.empty()) { session = Ort::Session(env, path.c_str(), options); }
		else
		{
			options.AddConfigEntry(
				"session.model_external_initializers_file_folder_path", path.parent_path().u8string().c_str());
			session = Ort::Session(env, seedBytes.data(), seedBytes.size(), options);
		}
	}
	void captureProfile()
	{
		if (!profileActive) { return; }
		Ort::AllocatorWithDefaultOptions allocator;
		const auto file = session.EndProfilingAllocated(allocator);
		profileActive = false;
		std::ifstream input(fs::u8path(file.get()));
		const auto events = Json::parse(input);
		Json nodes = Json::array();
		unsigned cpu = 0, dml = 0;
		for (const auto& event : events)
		{
			const auto args = event.value("args", Json::object());
			const auto provider = args.value("provider", std::string{});
			if (provider.empty()) { continue; }
			if (provider == "DmlExecutionProvider") { ++dml; }
			if (provider == "CPUExecutionProvider") { ++cpu; }
			if (nodes.size() < 128)
			{
				nodes.push_back({{"name", event.value("name", "")}, {"provider", provider},
					{"durationUs", event.value("dur", 0.0)}});
			}
		}
		providers = {{"dmlNodes", dml}, {"cpuNodes", cpu}, {"nodes", nodes}, {"scope", "session-profile"}};
		input.close();
		std::error_code error;
		fs::remove(fs::u8path(file.get()), error);
	}
	void unload()
	{
		if (session) { captureProfile(); }
		session = Ort::Session(nullptr);
		std::string{}.swap(seedBytes);
		providers = Json::object();
		owners.clear();
		releaseWhenUnused = false;
	}
	~ModelSession()
	{
		try
		{
			if (session) { captureProfile(); }
		}
		catch (...)
		{
		}
	}
};

} // namespace

struct ComputeRuntime::State
{
	std::string backend, id, epoch;
#ifdef ORT_API_MANUAL_INIT
	Module ort;
	Module directML;
#endif
	Ort::Env environment{ORT_LOGGING_LEVEL_WARNING, "SVSComputeWorker"};
	Device device;
	uint64_t nextHandle = 1, clock = 0;
	std::map<uint64_t, std::unique_ptr<ModelSession>> sessions;
	uint64_t trimCount = 0;
	Json memoryStatus()
	{
		uint64_t resident = 0;
		for (const auto& item : sessions)
		{
			resident += bool(item.second->session);
		}
		return {{"residentSessions", resident}, {"sessionHandles", sessions.size()}, {"trimCount", trimCount},
			{"resources", device.resourceUsage()}};
	}
	Json trim()
	{
		if (backend == "cpu" || backend == "directml")
		{
			for (auto& item : sessions)
			{
				item.second->unload();
			}
			device.releaseGpu();
			++trimCount;
		}
		return memoryStatus();
	}
	void releaseUnusedGpu()
	{
		for (const auto& item : sessions)
		{
			if (item.second->session) { return; }
		}
		device.releaseGpu();
	}
	void releaseVoice(const std::string& owner)
	{
		if (owner.empty()) { throw Error(SVSC_INVALID_ARGUMENT, "Missing voice owner"); }
		for (const auto& item : sessions)
		{
			auto& model = *item.second;
			if (!model.owners.erase(owner) || !model.owners.empty()) { continue; }
			if (model.references) { model.releaseWhenUnused = true; }
			else
			{
				model.unload();
			}
		}
		releaseUnusedGpu();
	}
	void release(uint64_t handle)
	{
		auto& model = find(handle);
		if (--model.references == 0 && model.releaseWhenUnused)
		{
			model.unload();
			releaseUnusedGpu();
		}
	}
	Json inventory()
	{
		Json devices = Json::array();
#ifdef SVSC_HAS_DML
		Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
		if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) { throw Error(SVSC_UNAVAILABLE, "DXGI unavailable"); }
		for (unsigned i = 0;; ++i)
		{
			Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
			const auto status = factory->EnumAdapters1(i, &adapter);
			if (status == DXGI_ERROR_NOT_FOUND) { break; }
			if (FAILED(status)) { throw Error(SVSC_UNAVAILABLE, "DXGI enumeration failed"); }
			DXGI_ADAPTER_DESC1 desc{};
			if (FAILED(adapter->GetDesc1(&desc))) { continue; }
			if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) { continue; }
			std::ostringstream key;
			key << "dxgi:" << std::hex << std::setfill('0') << std::setw(8) << uint32_t(desc.AdapterLuid.HighPart)
				<< ':' << std::setw(8) << desc.AdapterLuid.LowPart;
			const auto length = WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, nullptr, 0, nullptr, nullptr);
			std::string name(size_t(length), '\0');
			WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name.data(), length, nullptr, nullptr);
			name.pop_back();
			devices.push_back(
				{{"backend", "directml"}, {"device", key.str()}, {"name", name}, {"vendorId", desc.VendorId},
					{"deviceId", desc.DeviceId}, {"dedicatedBytes", desc.DedicatedVideoMemory}});
		}
#endif
		return {{"devices", devices}};
	}
	Json probe()
	{
		ModelSession model;
		model.seedBytes = fixtureModel();
		const auto directory = fs::temp_directory_path();
		model.path = directory / "svsc-probe.onnx";
		model.reset(environment, device, backend, id);
		float x[]{1, 2, 3, 4}, y[]{4, 3, 2, 1};
		int64_t shape[]{1, 4};
		const auto memory = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
		std::vector<Ort::Value> inputs;
		inputs.push_back(Ort::Value::CreateTensor<float>(memory, x, 4, shape, 2));
		inputs.push_back(Ort::Value::CreateTensor<float>(memory, y, 4, shape, 2));
		const char* names[]{"x", "y"};
		const char* outputs[]{"z"};
		const auto result = model.session.Run(Ort::RunOptions{}, names, inputs.data(), 2, outputs, 1);
		for (unsigned i = 0; i < 4; ++i)
		{
			if (result[0].GetTensorData<float>()[i] != 5)
			{
				throw Error(SVSC_BACKEND_FAILURE, "Add probe numerical failure");
			}
		}
		model.captureProfile();
		if (backend == "directml" && model.providers.value("dmlNodes", 0u) == 0)
		{
			throw Error(SVSC_BACKEND_FAILURE, "Add probe executed no DML nodes");
		}
		return {{"available", true}, {"effectiveBackend", backend}, {"effectiveDevice", id},
			{"providerEvidence", model.providers}};
	}

	ModelSession& find(uint64_t handle)
	{
		const auto found = sessions.find(handle);
		if (found == sessions.end() || !found->second->references)
		{
			throw Error(SVSC_INVALID_ARGUMENT, "Unknown or released worker session handle");
		}
		found->second->used = ++clock;
		return *found->second;
	}
	Json create(const Json& request)
	{
		auto model = request.at("model");
		const auto path = authorizedPath(
			fs::u8path(model.at("root").get<std::string>()), fs::u8path(model.at("relative").get<std::string>()));
		// Ownership stays outside the model identity. Untagged SDK clients share an anonymous owner.
		const auto owner = request.value("owner", std::string{});
		const auto seed = model.at("seed").get<uint32_t>();
		model.erase("seed");
		const auto key = model.dump();
		for (auto& entry : sessions)
		{
			if (entry.second->key == key && (entry.second->seedIndependent || entry.second->seed == seed))
			{
				entry.second->owners.insert(owner);
				entry.second->releaseWhenUnused = false;
				++entry.second->references;
				entry.second->used = ++clock;
				return {{"session", entry.first}, {"signature", entry.second->signature}};
			}
		}
		if (sessions.size() >= 32)
		{
			auto victim = sessions.end();
			for (auto iterator = sessions.begin(); iterator != sessions.end(); ++iterator)
			{
				if (iterator->second->references) { continue; }
				// Reclaim a released singer's cold entry before evicting another singer's hot model.
				if (!iterator->second->session)
				{
					victim = iterator;
					break;
				}
				if (victim == sessions.end() || iterator->second->used < victim->second->used) { victim = iterator; }
			}
			if (victim == sessions.end()) { throw Error(SVSC_LIMIT_EXCEEDED, "Worker session budget exhausted"); }
			sessions.erase(victim);
		}
		auto value = std::make_unique<ModelSession>();
		value->path = path;
		value->key = key;
		value->handle = nextHandle++;
		value->references = 1;
		value->owners.insert(owner);
		value->used = ++clock;
		value->seed = seed;
		value->readModel();
		value->reset(environment, device, backend, id);
		value->signature = {{"inputs", ports(value->session, true)}, {"outputs", ports(value->session, false)}};
		Json result{{"session", value->handle}, {"signature", value->signature}};
		sessions.emplace(value->handle, std::move(value));
		return result;
	}

	InferenceResult run(uint64_t handle, const std::vector<TensorView>& inputs, Cancellation& cancellation)
	{
		auto& model = find(handle);
		if (cancellation.cancelled.load()) { throw Error(SVSC_CANCELLED, "Cancelled before inference"); }
		if (inputs.size() > 256 || inputs.size() != model.signature["inputs"].size())
		{
			throw Error(SVSC_INVALID_ARGUMENT, "Input tensor count mismatch");
		}
		if (!model.session) { model.readModel(); }
		if (!model.session || (model.started && !model.seedBytes.empty()))
		{
			model.reset(environment, device, backend, id);
		}
		const auto memory = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
		std::vector<Ort::Value> values;
		std::vector<std::pair<uintptr_t, size_t>> inputRanges;
		std::vector<std::string> names, outputNames;
		std::map<std::string, int64_t> symbols;
		for (const auto& port : model.signature["inputs"])
		{
			const auto name = port.at("name").get<std::string>();
			const TensorView* tensor = nullptr;
			for (const auto& candidate : inputs)
			{
				if (candidate.name == name)
				{
					if (tensor) { throw Error(SVSC_INVALID_ARGUMENT, "Duplicate tensor name"); }
					tensor = &candidate;
				}
			}
			if (!tensor) { throw Error(SVSC_INVALID_ARGUMENT, "Missing tensor " + name); }
			const auto type = tensor->dtype;
			const auto& dims = tensor->dims;
			const auto bytes = tensorBytes(type, dims);
			if (type != port.at("dtype") || dims.size() != port.at("dims").size() || tensor->bytes != bytes)
			{
				throw Error(SVSC_INVALID_ARGUMENT, "Invalid tensor dtype/rank/bytes: " + name);
			}
			for (size_t i = 0; i < dims.size(); ++i)
			{
				const auto fixed = port["dims"][i].get<int64_t>();
				const auto symbol = port["symbols"][i].get<std::string>();
				if (fixed >= 0 && fixed != dims[i])
				{
					throw Error(SVSC_INVALID_ARGUMENT, "Static tensor dimension mismatch: " + name);
				}
				if (!symbol.empty())
				{
					const auto inserted = symbols.emplace(symbol, dims[i]);
					if (!inserted.second && inserted.first->second != dims[i])
					{
						throw Error(SVSC_INVALID_ARGUMENT, "Symbolic dimension mismatch: " + symbol);
					}
				}
			}
			validateValues(type, tensor->data, bytes);
			names.push_back(name);
			// The ABI accepts unaligned byte arrays. Only aligned inputs can be borrowed by ORT.
			if (bytes && reinterpret_cast<uintptr_t>(tensor->data) % width(type))
			{
				Ort::AllocatorWithDefaultOptions allocator;
				auto aligned
					= Ort::Value::CreateTensor(allocator, dims.data(), dims.size(), ONNXTensorElementDataType(type));
				std::memcpy(aligned.GetTensorMutableRawData(), tensor->data, bytes);
				values.push_back(std::move(aligned));
			}
			else
			{
				values.push_back(Ort::Value::CreateTensor(memory, const_cast<void*>(tensor->data), bytes, dims.data(),
					dims.size(), ONNXTensorElementDataType(type)));
			}
			inputRanges.emplace_back(reinterpret_cast<uintptr_t>(values.back().GetTensorRawData()), bytes);
		}
		for (const auto& port : model.signature["outputs"])
		{
			outputNames.push_back(port.at("name").get<std::string>());
		}
		std::vector<const char*> inputPointers, outputPointers;
		for (const auto& name : names)
		{
			inputPointers.push_back(name.c_str());
		}
		for (const auto& name : outputNames)
		{
			outputPointers.push_back(name.c_str());
		}
		auto options = std::make_shared<Ort::RunOptions>();
		std::atomic_store(&cancellation.options, options);
		struct ClearOptions
		{
			Cancellation& cancellation;
			~ClearOptions() { std::atomic_store(&cancellation.options, std::shared_ptr<Ort::RunOptions>{}); }
		} clear{cancellation};
		if (cancellation.cancelled.load()) { throw Error(SVSC_CANCELLED, "Cancelled before inference"); }

		const auto started = std::chrono::steady_clock::now();
		InferenceResult result;
		result.storage = std::make_shared<OutputStorage>();
		auto& outputs = result.storage->values;
		try
		{
			// Even a failed or cancelled Run can advance the random generator.
			model.started = true;
			outputs = model.session.Run(*options, inputPointers.data(), values.data(), values.size(),
				outputPointers.data(), outputPointers.size());
		}
		catch (const Ort::Exception&)
		{
			if (cancellation.cancelled.load()) { throw Error(SVSC_CANCELLED, "Inference cancelled"); }
			throw;
		}
		if (cancellation.cancelled.load()) { throw Error(SVSC_CANCELLED, "Inference cancelled"); }
		const auto milliseconds
			= std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
		if (outputs.size() > 256) { throw Error(SVSC_LIMIT_EXCEEDED, "Too many output tensors"); }
		size_t offset = 0;
		for (size_t i = 0; i < outputs.size(); ++i)
		{
			const auto info = outputs[i].GetTensorTypeAndShapeInfo();
			const auto type = uint32_t(info.GetElementType());
			auto dims = info.GetShape();
			const auto bytes = tensorBytes(type, dims);
			offset = (offset + 7) & ~size_t(7);
			if (offset > BufferLimit || bytes > BufferLimit - offset)
			{
				throw Error(SVSC_LIMIT_EXCEEDED, "Output tensors exceed shared budget");
			}
			validateValues(type, outputs[i].GetTensorRawData(), bytes);
			// Pass-through graphs may return a view into an input borrowed only for this call.
			const auto address = reinterpret_cast<uintptr_t>(outputs[i].GetTensorRawData());
			for (const auto& [start, length] : inputRanges)
			{
				if (bytes && address >= start && address - start < length)
				{
					Ort::AllocatorWithDefaultOptions allocator;
					auto owned = Ort::Value::CreateTensor(
						allocator, dims.data(), dims.size(), ONNXTensorElementDataType(type));
					std::memcpy(owned.GetTensorMutableRawData(), outputs[i].GetTensorRawData(), bytes);
					outputs[i] = std::move(owned);
					break;
				}
			}
			result.outputs.push_back(
				{std::move(outputNames[i]), type, std::move(dims), bytes, outputs[i].GetTensorRawData()});
			offset += bytes;
		}
		model.captureProfile();
		result.execution = {{"effectiveBackend", backend}, {"effectiveDevice", id}, {"workerEpoch", epoch},
			{"runtimeVersion", RuntimeVersion}, {"runMilliseconds", milliseconds},
			{"resources", device.resourceUsage()}, {"providerEvidence", model.providers}};
#ifdef _WIN32
		result.execution["processId"] = GetCurrentProcessId();
#endif
		return result;
	}

	State(const fs::path& directory, std::string type, std::string deviceId, std::string workerEpoch)
		: backend(std::move(type))
		, id(std::move(deviceId))
		, epoch(std::move(workerEpoch))
#ifdef ORT_API_MANUAL_INIT
		, ort(acquireOrt(directory))
#endif
	{
#if defined(ORT_API_MANUAL_INIT) && defined(SVSC_HAS_DML)
		if (backend == "directml")
		{
			directML = loadModule(directory / "DirectML.dll");
			device.createDevice
				= reinterpret_cast<decltype(&DMLCreateDevice)>(GetProcAddress(directML.get(), "DMLCreateDevice"));
			if (!device.createDevice) { throw Error(SVSC_UNAVAILABLE, "DirectML.dll is missing DMLCreateDevice"); }
		}
#endif
	}

	Error classify(const Ort::Exception& error) const
	{
		const std::string text = error.what();
		const bool backendError = backend == "directml"
			&& (error.GetOrtErrorCode() == ORT_NOT_IMPLEMENTED || text.find("DML") != std::string::npos
				|| text.find("DirectML") != std::string::npos || text.find("0x8007000E") != std::string::npos
				|| text.find("DXGI_ERROR") != std::string::npos);
		return Error(backendError ? SVSC_BACKEND_FAILURE : SVSC_INVALID_ARGUMENT, text);
	}
};

ComputeRuntime::ComputeRuntime(const fs::path& directory, std::string backend, std::string device, std::string epoch)
{
#ifndef ORT_API_MANUAL_INIT
	if (std::string(OrtGetApiBase()->GetVersionString()) != "1.23.0")
	{
		throw Error(SVSC_VERSION_MISMATCH, "ORT version mismatch");
	}
#endif
	m_state = std::make_unique<State>(directory, std::move(backend), std::move(device), std::move(epoch));
}

ComputeRuntime::~ComputeRuntime() = default;

Json ComputeRuntime::control(const Json& request)
{
	try
	{
		const auto operation = request.at("op").get<std::string>();
		if (operation == "session") { return m_state->create(request); }
		if (operation == "inventory") { return m_state->inventory(); }
		if (operation == "probe") { return m_state->probe(); }
		if (operation == "trim") { return m_state->trim(); }
		if (operation == "memory") { return m_state->memoryStatus(); }
		if (operation == "release")
		{
			m_state->release(request.at("session").get<uint64_t>());
			return Json::object();
		}
		if (operation == "releaseVoice")
		{
			m_state->releaseVoice(request.at("owner").get<std::string>());
			return Json::object();
		}
		throw Error(SVSC_INVALID_ARGUMENT, "Unknown compute operation");
	}
	catch (const Ort::Exception& error)
	{
		throw m_state->classify(error);
	}
}

InferenceResult ComputeRuntime::run(uint64_t session, const std::vector<TensorView>& inputs, Cancellation& cancellation)
{
	try
	{
		return m_state->run(session, inputs, cancellation);
	}
	catch (const Ort::Exception& error)
	{
		throw m_state->classify(error);
	}
}
} // namespace svsc
