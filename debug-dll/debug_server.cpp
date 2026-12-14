#include "debug_server.h"
#include "debugger.h"
#include "debugger_session.h"
#include <deque>
#include <format>
#include <iostream>
#include <print>

using namespace bf2py;
using asio::ip::tcp;
using nlohmann::json;

namespace {
	// The socket, sequence counter and outgoing buffers belong exclusively
	// to the one io_context runner. Output also arrives from console readers.
	struct connection : std::enable_shared_from_this<connection> {
		tcp::socket socket;
		std::deque<std::string> pending;
		int sequence = 0;
		bool closing = false;

		explicit connection(tcp::socket peer) : socket(std::move(peer)) {}

		void close() {
			closing = true;
			asio::error_code ignored;
			socket.close(ignored);
		}

		void send(json packet) {
			if (closing)
				return;
			packet["seq"] = ++sequence;
			auto body = packet.dump(-1, ' ', false, json::error_handler_t::replace);
			pending.push_back(std::format("Content-Length: {}\r\n\r\n{}", body.size(), body));
			if (pending.size() == 1)
				write();
		}

		void write() {
			asio::async_write(socket, asio::buffer(pending.front()),
				[self = shared_from_this()](asio::error_code ec, std::size_t) {
					self->pending.pop_front();
					if (ec)
						self->close();
					else if (!self->pending.empty())
						self->write();
					else if (self->closing)
						self->close();
				});
		}

		asio::awaitable<void> read(debugger_session& session) {
			asio::streambuf buffer;
			for (;;) {
				co_await asio::async_read_until(socket, buffer, "\r\n\r\n", asio::use_awaitable);
				std::istream stream(&buffer);
				std::string header;
				std::size_t length = 0;
				while (std::getline(stream, header) && header != "\r") {
					if (header.starts_with("Content-Length:"))
						length = std::stoul(header.substr(15));
				}
				if (!length)
					throw std::runtime_error("Missing DAP content length");
				if (buffer.size() < length)
					co_await asio::async_read(socket, buffer, asio::transfer_exactly(length - buffer.size()), asio::use_awaitable);
				std::string body(length, '\0');
				stream.read(body.data(), length);
				if (!session.receive(json::parse(body)))
					co_return;
			}
		}
	};
}

asio::awaitable<void> debug_server::run()
{
	tcp::acceptor acceptor(_ctx, {asio::ip::address_v4::loopback(), 5678});
	for (;;) {
		auto peer = std::make_shared<connection>(co_await acceptor.async_accept(asio::use_awaitable));
		auto session = std::make_shared<debugger_session>(_debugger, [this, weak = std::weak_ptr(peer)](json packet) {
			if (auto target = weak.lock()) {
				asio::post(_ctx, [target, packet = std::move(packet)]() mutable {
					target->send(std::move(packet));
				});
			}
		});
		try {
			co_await peer->read(*session);
			// The disconnect acknowledgement is already posted. Flush it
			// before closing, without holding up the Python thread.
			asio::post(_ctx, [peer] {
				peer->closing = true;
				if (peer->pending.empty())
					peer->close();
			});
		} catch (const std::exception&) {
			// Includes EOF, a cancelled read after a write error, and bad JSON.
			peer->close();
		}
		_debugger.detach();
	}
}

void debug_server::start()
{
	asio::co_spawn(_ctx, run(), [this](std::exception_ptr error) {
		_debugger.detach();
		if (error) {
			try {
				std::rethrow_exception(error);
			} catch (const std::exception& e) {
				std::println(stderr, "Debugger listener failed: {}", e.what());
			}
		}
	});
	_runner = std::jthread([this] { _ctx.run(); });
}

void debug_server::stop()
{
	_ctx.stop();
	if (_runner.joinable())
		_runner.join();
	_debugger.detach();
}
