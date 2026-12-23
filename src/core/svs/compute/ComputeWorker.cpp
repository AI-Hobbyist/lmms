#include <iostream>

#include "ComputeRuntime.h"
#include "ComputeTransport.h"
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

namespace svsc {
class Server
{
	std::string epoch;
	uint64_t lastRequest = 0;
	ComputeRuntime runtime;

	Json run(const Json& request)
	{
		const auto bufferName = request.at("buffer").get<std::string>();
		if (bufferName.rfind("svsc-", 0) != 0
			|| bufferName.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") != std::string::npos)
		{
			throw Error(SVSC_INVALID_ARGUMENT, "Invalid shared buffer identity");
		}
		SharedBuffer buffer(bufferName);
		if (buffer.cancelled())
		{
			throw Error(SVSC_CANCELLED, "Cancelled before inference");
		}
		const auto& tensors = request.at("inputs");
		if (!tensors.is_array() || tensors.size() > 256)
		{
			throw Error(SVSC_INVALID_ARGUMENT, "Invalid input tensor list");
		}
		std::vector<TensorView> inputs;
		for (const auto& tensor : tensors)
		{
			const auto offset = tensor.at("offset").get<uint64_t>();
			const auto bytes = tensor.at("bytes").get<uint64_t>();
			if (offset % 8 || offset > BufferLimit || bytes > BufferLimit - offset)
			{
				throw Error(SVSC_INVALID_ARGUMENT, "Invalid shared input tensor offset or size");
			}
			inputs.push_back({tensor.at("name").get<std::string>(), tensor.at("dtype").get<uint32_t>(),
				tensor.at("dims").get<std::vector<int64_t>>(), size_t(bytes), buffer.payload() + offset});
		}

		Cancellation cancellation;
		std::atomic<bool> done{false};
		std::exception_ptr cancelError;
		std::thread monitor([&] {
			while (!done.load())
			{
				if (buffer.cancelled())
				{
					try
					{
						cancellation.cancel();
					}
					catch (...)
					{
						cancelError = std::current_exception();
					}
					return;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			}
		});
		InferenceResult result;
		try
		{
			result = runtime.run(request.at("session").get<uint64_t>(), inputs, cancellation);
		}
		catch (...)
		{
			done.store(true);
			monitor.join();
			throw;
		}
		done.store(true);
		monitor.join();
		if (cancelError) { std::rethrow_exception(cancelError); }
		if (buffer.cancelled())
		{
			throw Error(SVSC_CANCELLED, "Inference cancelled");
		}

		// Stage all outputs before overwriting shared inputs, which an output may alias.
		Json outputs = Json::array();
		std::vector<std::vector<uint8_t>> copies;
		size_t offset = 0;
		for (const auto& tensor : result.outputs)
		{
			offset = (offset + 7) & ~size_t(7);
			copies.emplace_back(tensor.bytes);
			if (tensor.bytes) { std::memcpy(copies.back().data(), tensor.data, tensor.bytes); }
			outputs.push_back({{"name", tensor.name}, {"dtype", tensor.dtype}, {"dims", tensor.dims},
				{"bytes", tensor.bytes}, {"offset", offset}});
			offset += tensor.bytes;
		}
		for (size_t i = 0; i < copies.size(); ++i)
		{
			if (!copies[i].empty())
			{
				std::memcpy(buffer.payload() + outputs[i]["offset"].get<size_t>(), copies[i].data(), copies[i].size());
			}
		}
		return {{"outputs", std::move(outputs)}, {"execution", std::move(result.execution)}};
	}

public:
	Server(std::string type, std::string deviceId, std::string workerEpoch)
		: epoch(std::move(workerEpoch))
		, runtime({}, std::move(type), std::move(deviceId), epoch)
	{
	}
	Json respond(const Json& request)
	{
		Json response{{"version", ProtocolVersion},
					  {"epoch", epoch},
					  {"request", request.value("request", uint64_t(0))},
					  {"status", SVSC_OK}};
		response["workerProcessId"] =
#ifdef _WIN32
			GetCurrentProcessId();
#else
			getpid();
#endif
		try
		{
			if (request.value("version", 0u) != ProtocolVersion || request.value("epoch", std::string{}) != epoch
				|| request.value("request", uint64_t(0)) <= lastRequest)
			{
				throw Error(SVSC_INVALID_ARGUMENT, "Invalid worker request version/epoch/sequence");
			}
			lastRequest = request.at("request").get<uint64_t>();
			const auto operation = request.at("op").get<std::string>();
			if (operation == "hello")
			{
				response["runtime"] = RuntimeVersion;
				response["processId"] =
#ifdef _WIN32
					GetCurrentProcessId();
#else
					getpid();
#endif
			}
			else if (operation == "run")
			{
				response.update(run(request));
			}
			else
			{
				response.update(runtime.control(request));
			}
		}
		catch (const Error& error)
		{
			response["status"] = error.status;
			response["error"] = error.what();
		}
		catch (const std::exception& error)
		{
			response["status"] = SVSC_INVALID_ARGUMENT;
			response["error"] = error.what();
		}
		return response;
	}
};
} // namespace svsc

int main(int argc, char** argv)
{
	if (argc != 4)
	{
		return 2;
	}
#ifdef _WIN32
	_setmode(_fileno(stdin), _O_BINARY);
	_setmode(_fileno(stdout), _O_BINARY);
#endif
	try
	{
		svsc::Server server(argv[1], argv[2], argv[3]);
		while (true)
		{
			uint32_t size = 0;
			if (!std::cin.read(reinterpret_cast<char*>(&size), sizeof(size)))
			{
				return 0;
			}
			if (!size || size > svsc::ControlLimit)
			{
				return 3;
			}
			std::string bytes(size, '\0');
			if (!std::cin.read(bytes.data(), size))
			{
				return 3;
			}
			const auto response = server.respond(svsc::Json::parse(bytes)).dump();
			if (response.size() > svsc::ControlLimit)
			{
				return 3;
			}
			const auto responseSize = uint32_t(response.size());
			std::cout.write(reinterpret_cast<const char*>(&responseSize), sizeof(responseSize));
			std::cout.write(response.data(), response.size());
			std::cout.flush();
		}
	}
	catch (const std::exception& error)
	{
		std::cerr << error.what() << std::endl;
		return 1;
	}
}
