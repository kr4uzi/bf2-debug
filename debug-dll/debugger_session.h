#pragma once
#include "python.h"
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <nlohmann/json.hpp>
#include <unordered_map>
#include <variant>

namespace bf2py {
	class debugger;
	class debugger_session : public std::enable_shared_from_this<debugger_session> {
		using json = nlohmann::json;
		debugger& _debugger;
		std::function<void(json)> _send;
		std::mutex _mutex;
		std::condition_variable _ready;
		std::deque<json> _requests;
		bool _closed = false;
		bool _paused = false;
		std::atomic<std::uint32_t> _thread{0};

		// Only the trace callback may touch Python objects. Clear all handles
		// there before returning to Python, even when the client vanishes.
		std::uint32_t _nextId = 1;
		std::unordered_map<std::uint32_t, PyNewRef> _frame_refs;
		std::unordered_map<std::uint32_t, PyNewRef> _var_refs;
		std::unordered_map<std::uint32_t, std::variant<std::string, PyFrameObject*>> _source_refs;
		std::unordered_map<std::string, std::string> _zipcache;

	public:
		debugger_session(debugger& debugger, std::function<void(json)> send);
		bool receive(json packet);
		void close();
		void send_modpath(const std::string& modPath);
		void send_output(const std::string& output);

		void poll(std::uint32_t thread);
		void interact(PyFrameObject* frame, const std::string& reason, const std::string& text = {});

	private:
		void respond(const json& packet, const json& body = json::object(), bool success = true);
		void error(const json& packet, const std::string& message);
		void configure(const json& packet);
		bool process(const json& packet, PyFrameObject* frame);
		void handle_threads(const json& packet);
		void handle_stackTrace(const json& packet, PyFrameObject* current);
		void handle_scopes(const json& packet);
		void handle_variables(const json& packet);
		void handle_source(const json& packet);
		void handle_evaluate(const json& packet, PyFrameObject* current);
	};
}
