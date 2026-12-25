#pragma once
#include <cstdio>
#include <functional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace bf2py {
	class output_redirect
	{
		using callback_type = std::function<void(std::u8string)>;
		std::FILE* _out = nullptr;
		int _out_alias_fd = -1;
		int _read_fd = -1;
		int _read_error = 0;
		callback_type _callback;
		callback_type _err_callback;
		std::thread _reader;

		void read_lines();
		bool fail(int error);
		bool fail(std::string_view message);

	public:
		~output_redirect();

		void callback(callback_type callback) { _callback = std::move(callback); }
		callback_type callback() const { return _callback; }

		void err_callback(callback_type callback) { _err_callback = std::move(callback); }
		callback_type err_callback() const { return _err_callback; }

		// Configure callbacks and buffering before start. The caller owns the
		// stream and must keep it open through stop, including the final callback.
		bool start(std::FILE* out);
		bool stop();
		int output_fd() const { return _out_alias_fd; }
	};
}
