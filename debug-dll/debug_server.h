#pragma once
#include "asio.h"
#include <thread>

namespace bf2py {
	class debugger;
	class debug_server {
		debugger& _debugger;
		asio::io_context _ctx;
		std::jthread _runner;
		asio::awaitable<void> run();

	public:
		explicit debug_server(debugger& target) : _debugger(target) {}
		void start();
		void stop();
	};
}
