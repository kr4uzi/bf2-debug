#include "debugger_session.h"
#include "debugger.h"
#include <format>
#include <libzippp/libzippp.h>
using namespace bf2py;
using namespace nlohmann;

debugger_session::debugger_session(debugger& debugger, std::function<void(json)> send)
	: _debugger(debugger), _send(std::move(send))
{
}

void debugger_session::respond(const json& request, const json& body, bool success)
{
	_send({
		{ "type", "response" },
		{ "request_seq", request.at("seq") },
		{ "success", success },
		{ "command", request.at("command") },
		{ "body", body }
	});
}

void debugger_session::error(const json& request, const std::string& message)
{
	_send({
		{ "type", "response" }, { "request_seq", request.at("seq") },
		{ "success", false }, { "command", request.at("command") }, { "message", message }
	});
}

void debugger_session::send_modpath(const std::string& modPath)
{
	_send({ {"type", "event"}, {"event", "bf2py"},
		{"body", {{"type", "modpath"}, {"data", modPath}}} });
}

void debugger_session::send_output(const std::string& output)
{
	_send({ {"type", "event"}, {"event", "output"},
		{"body", {{"category", "console"}, {"output", output}}} });
}

// Called by the I/O thread. Only the trace callback consumes queued requests.
bool debugger_session::receive(json packet)
{
	if (packet.at("type") != "request")
		return true;
	const auto command = packet.at("command").get<std::string>();
	if (command == "initialize") {
		respond(packet, {
			{ "supportsConfigurationDoneRequest", true },
			{ "supportsConditionalBreakpoints", true },
			{ "exceptionBreakpointFilters", json::array({
				{ {"filter", "always"}, {"label", "Raised exceptions"} },
				{ {"filter", "unhandled"}, {"label", "Unhandled exceptions (best effort)"} }
			}) }
		});
		_send({ {"type", "event"}, {"event", "initialized"} });
	} else if (command == "attach") {
		respond(packet);
	} else if (command == "configurationDone") {
		respond(packet);
		_debugger.attach(shared_from_this());
	} else if (command == "disconnect") {
		respond(packet);
		close();
		return false;
	} else {
		std::unique_lock lock(_mutex);
		if (_closed)
			return false;
		const bool settings = command == "setBreakpoints" || command == "setExceptionBreakpoints" || command == "pause";
		if (settings) {
			// VS Code waits for these responses before configurationDone,
			// possibly before Python has executed even one line.
			if (command == "setBreakpoints") {
				const auto& args = packet.at("arguments");
				auto path = args.at("source").value("path", "");
				auto result = json::array();
				for (const auto& bp : args.value("breakpoints", json::array()))
					result.push_back({ {"verified", !path.empty() && bp.contains("line")} });
				respond(packet, { {"breakpoints", result} });
			} else {
				respond(packet);
			}
		} else if (!_paused) {
			if (command == "threads") {
				auto threads = json::array();
				auto id = _thread.load();
				if (id)
					threads.push_back({ {"id", id}, {"name", "bf2"} });
				respond(packet, { {"threads", threads} });
			} else {
				error(packet, "Request requires a stopped thread");
			}
			return true;
		} else if (command == "continue" || command == "next" || command == "stepIn" || command == "stepOut") {
			// Don't let further scope requests queue behind a resume.
			_paused = false;
		}
		_requests.push_back(std::move(packet));
		lock.unlock();
		_ready.notify_one();
	}
	return true;
}

void debugger_session::close()
{
	{
		std::lock_guard lock(_mutex);
		_closed = true;
		_requests.clear();
	}
	_ready.notify_all();
}

void debugger_session::configure(const json& packet)
{
	const auto& command = packet.at("command");
	if (command == "setBreakpoints") {
		const auto& args = packet.at("arguments");
		const auto path = args.at("source").value("path", "");
		if (!path.empty()) {
			_debugger.clear_breaks(path);
			for (const auto& bp : args.value("breakpoints", json::array()))
				if (bp.contains("line"))
					_debugger.set_break(path, bp.at("line").get<int>(), false, bp.value("condition", ""));
		}
	} else if (command == "setExceptionBreakpoints") {
		auto mode = bdb::exception_mode::NEVER;
		for (const auto& filter : packet.at("arguments").at("filters")) {
			if (filter == "always") {
				mode = bdb::exception_mode::ALL_EXCEPTIONS;
				break;
			}
			if (filter == "unhandled")
				mode = bdb::exception_mode::UNHANDLED_EXCEPTION;
		}
		_debugger.set_exception_mode(mode);
	} else if (command == "pause") {
		_debugger.pause();
	}
}

void debugger_session::poll(std::uint32_t thread)
{
	_thread.store(thread);
	std::unique_lock lock(_mutex);
	while (!_requests.empty()) {
		auto packet = std::move(_requests.front());
		_requests.pop_front();
		lock.unlock();
		configure(packet);
		lock.lock();
	}
}

void debugger_session::interact(PyFrameObject* frame, const std::string& reason, const std::string& text)
{
	struct clear_handles {
		debugger_session& owner;
		~clear_handles() {
			owner._source_refs.clear();
			owner._var_refs.clear();
			owner._frame_refs.clear();
		}
	} guard{*this};

	std::unique_lock lock(_mutex);
	if (_closed)
		return;
	_paused = true;
	json body = { {"reason", reason}, {"threadId", frame->f_tstate->thread_id}, {"allThreadsStopped", true} };
	if (!text.empty())
		body["text"] = text;
	_send({ {"type", "event"}, {"event", "stopped"}, {"body", std::move(body)} });
	for (;;) {
		_ready.wait(lock, [&] { return _closed || !_requests.empty(); });
		if (_closed) {
			_debugger.set_continue();
			return;
		}
		auto packet = std::move(_requests.front());
		_requests.pop_front();
		lock.unlock();
		try {
			PyErrorScope errors;
			if (process(packet, frame))
				return;
		} catch (const std::exception& e) {
			error(packet, e.what());
		}
		lock.lock();
	}
}

bool debugger_session::process(const json& packet, PyFrameObject* frame)
{
	const auto& command = packet.at("command");
	if (command == "threads")
		handle_threads(packet);
	else if (command == "stackTrace")
		handle_stackTrace(packet, frame);
	else if (command == "scopes")
		handle_scopes(packet);
	else if (command == "variables")
		handle_variables(packet);
	else if (command == "source")
		handle_source(packet);
	else if (command == "evaluate")
		handle_evaluate(packet, frame);
	else if (command == "setBreakpoints" || command == "setExceptionBreakpoints" || command == "pause")
		configure(packet);
	else {
		if (command == "continue")
			_debugger.set_continue();
		else if (command == "next")
			_debugger.set_next(frame);
		else if (command == "stepIn")
			_debugger.set_step();
		else if (command == "stepOut")
			_debugger.set_return(frame);
		else {
			error(packet, "Unsupported request");
			return false;
		}
		respond(packet);
		return true;
	}
	return false;
}

void debugger_session::handle_threads(const json& packet)
{
	auto threads = json::array();
	for (auto interpreter = PyInterpreterState_Head(); interpreter; interpreter = PyInterpreterState_Next(interpreter)) {
		for (auto thread = PyInterpreterState_ThreadHead(interpreter); thread; thread = PyThreadState_Next(thread)) {
			auto threadName = !thread->next ? "bf2 (main)" : std::format("bf2 ({})", thread->thread_id);
			threads.push_back({
				{ "id", thread->thread_id },
				{ "name", threadName }
			});
		}
	}

	respond(packet, {
		{ "threads", threads }
	});
}

void debugger_session::handle_stackTrace(const json& packet, PyFrameObject* current)
{
	const auto threadId = packet.at("arguments").at("threadId").get<std::uint32_t>();
	PyFrameObject* frame = nullptr;
	if (threadId == static_cast<std::uint32_t>(current->f_tstate->thread_id)) {
		frame = current;
	}
	else {
		for (auto interpreter = PyInterpreterState_Head(); interpreter; interpreter = PyInterpreterState_Next(interpreter)) {
			for (auto thread = PyInterpreterState_ThreadHead(interpreter); thread; thread = PyThreadState_Next(thread)) {
				if (thread->thread_id == threadId) {
					frame = thread->frame;
					break;
				}
			}
		}
	}

	if (frame == nullptr) {
		respond(packet, {
			{ "error", std::format("Invalid threadId '{}'", threadId) }
		}, false);
		return;
	}

	auto stackFrames = json::array();
	for (; frame; frame = frame->f_back) {
		const auto frameId = _nextId++;
		assert(frame->f_code && "f_code is never NULL");

		auto filename = _debugger.canonic(PyString_AsString(frame->f_code->co_filename));
		auto source = json::object();
		source["name"] = filename;

		if (filename.starts_with("<") && filename.ends_with(">")) {
			auto sourceRef = _nextId++;
			source["sourceReference"] = sourceRef;
			_source_refs.emplace(sourceRef, frame);
		}
		else if (filename.contains(".zip")) {
			auto sourceRef = _nextId++;
			source["sourceReference"] = sourceRef;
			_source_refs.emplace(sourceRef, filename);
		}
		else {
			source["path"] = filename;
		}

		_frame_refs.emplace(frameId, PyNewRef::borrow(reinterpret_cast<PyObject*>(frame)));
		stackFrames.push_back({
			{ "id", frameId },
			{ "name", PyString_AsString(frame->f_code->co_name) },
			{ "line", frame->f_lineno },
			{ "column", 1 },
			{ "source", source }
		});
	}

	respond(packet, {
		{ "stackFrames", stackFrames }
	});
}

void debugger_session::handle_scopes(const json& packet)
{
	const auto frameId = packet.at("arguments").at("frameId").get<std::uint32_t>();
	const auto it = _frame_refs.find(frameId);
	if (it == _frame_refs.end()) {
		respond(packet, {
			{ "error", std::format("Invalid frameId '{}'", frameId) }
		}, false);
		return;
	}

	auto scopes = json::array();
	auto frame = reinterpret_cast<PyFrameObject*>(it->second.get());
	PyFrame_FastToLocals(frame);

	if (frame->f_locals) {
		const auto refId = _nextId++;
		scopes.push_back({
			{ "name", "Locals" },
			{ "presentationHint", "locals" },
			{ "variablesReference", refId }
		});
		_var_refs.emplace(refId, PyNewRef::borrow(frame->f_locals));
	}

	if (frame->f_globals && frame->f_globals != frame->f_locals) {
		const auto refId = _nextId++;
		scopes.push_back({
			{ "name", "Globals" },
			{ "variablesReference", refId }
		});
		_var_refs.emplace(refId, PyNewRef::borrow(frame->f_globals));
	}

	respond(packet, {
		{ "scopes", scopes }
	});
}

void debugger_session::handle_variables(const json& packet)
{
	const auto varId = packet.at("arguments").at("variablesReference").get<std::uint32_t>();
	auto it = _var_refs.find(varId);
	if (it == _var_refs.end()) {
		respond(packet, {
			{ "error", std::format("Invalid variablesReference '{}'", varId) }
		}, false);
		return;
	}

	// currently only dicts are stored in var_refs
	// __str__ can change the original dictionary during enumeration.
	PyNewRef snapshot = PyDict_Copy(it->second);
	if (!snapshot) {
		error(packet, "Unable to snapshot dictionary");
		return;
	}
	PyObject* key, * value;
#if PY_VERSION_HEX >= 0x02050000
	Py_ssize_t pos = 0;
#else
	int pos = 0;
#endif

	auto variables = json::array();
	while (PyDict_Next(snapshot, &pos, &key, &value)) {
		std::string type;
		std::uint32_t varId = 0;
		if (PyBool_Check(value)) {
			type = "bool";
		}
		else if (PyInt_Check(value)) {
			type = "int";
		}
		else if (PyFloat_Check(value)) {
			type = "float";
		}
		else if (PyString_Check(value)) {
			type = "string";
		}
		else if (PyList_Check(value)) {
			type = "list";
		}
		else if (PyDict_Check(value)) {
			type = "dict";
			varId = _nextId++;
			_var_refs.emplace(varId, PyNewRef::borrow(value));
		}
		else {
			type = "object";
		}

		auto variable = json::object({
			{ "name", py_utils::string(key) },
			{ "type", type },
			{ "value", py_utils::string(value) },
			{ "variablesReference", varId }
		});

		variables.push_back(variable);
	}

	respond(packet, {
		{ "variables", variables }
	});
}

void debugger_session::handle_source(const json& packet)
{
	const auto sourceRef = packet.at("arguments").at("sourceReference").get<std::uint32_t>();
	auto rit = _source_refs.find(sourceRef);
	if (rit == _source_refs.end()) {
		respond(packet, {
			{ "error", std::format("Invalid source reference '{}'", sourceRef) }
		}, false);
		return;
	}

	auto visitor = [&](auto&& arg) -> std::string {
		using T = std::decay_t<decltype(arg)>;
		if constexpr (std::is_same_v<T, PyFrameObject*>) {
			return py_utils::dis(arg->f_code);
		}
		else if constexpr (std::is_same_v<T, std::string>) {
			auto& filename = arg;
			auto it = _zipcache.find(filename);
			if (it != _zipcache.end()) {
				return it->second;
			}
			else {
				try {
					if (filename.contains(".zip")) {
						auto path = filename.substr(0, filename.find(".zip") + 4);
						libzippp::ZipArchive zf(path);
						zf.open(libzippp::ZipArchive::ReadOnly);
						libzippp::ZipEntry entry = zf.getEntry(filename.substr(filename.find(".zip") + 5));
						auto it = _zipcache.emplace(filename, entry.readAsText());
						return it.first->second;
					}
					return filename;
				}
				catch (const std::exception& e) {
					return std::format("err: {}", e.what());
				}
			}
		}
		};

	const auto content = std::visit(visitor, rit->second);
	respond(packet, {
		{ "content", content }
	});
}

void debugger_session::handle_evaluate(const json& packet, PyFrameObject* current)
{
	const auto& args = packet.at("arguments");
	auto frame = current;
	if (args.contains("frameId")) {
		auto it = _frame_refs.find(args.at("frameId").get<std::uint32_t>());
		if (it == _frame_refs.end()) {
			error(packet, "Invalid frameId");
			return;
		}
		frame = reinterpret_cast<PyFrameObject*>(it->second.get());
	}
	PyFrame_FastToLocals(frame);
	auto expression = args.at("expression").get<std::string>();
	auto result = py_utils::call([&]() -> PyObject* {
		PyNewRef code = Py_CompileString(expression.c_str(), "<evaluate>", Py_single_input);
		if (code) {
			auto value = PyEval_EvalCode(reinterpret_cast<PyCodeObject*>(code.get()), frame->f_globals, frame->f_locals);
			if (value)
				return value;
		}

		PyErr_Print();
		return nullptr;
	});
	if (!result) {
		error(packet, std::string(result.error().begin(), result.error().end()));
		return;
	}
	auto& output = result->err.empty() ? result->out : result->err;
	std::string message(output.begin(), output.end());
	if (!result->result) {
		error(packet, message.empty() ? "Evaluation failed" : message);
		return;
	}
	if (result->result.get() != Py_None)
		message = py_utils::string(result->result, true);
	respond(packet, { {"result", message}, {"variablesReference", 0} });
}
