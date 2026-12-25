#include "debug_server.h"
#include "debugger.h"
#include "debugger_session.h"
#include <chrono>
#include <deque>
#include <format>
#include <iostream>
#include <print>

using namespace bf2py;
using asio::ip::tcp;
using nlohmann::json;

namespace bf2py {
	// The socket, sequence counter and outgoing buffers belong exclusively
	// to the one io_context runner. Output also arrives from console readers.
	struct debug_server::connection : std::enable_shared_from_this<debug_server::connection> {
		tcp::socket socket;
		asio::steady_timer deadline{socket.get_executor()};
		std::deque<std::string> pending;
		int sequence = 0;
		bool closing = false;

		explicit connection(tcp::socket peer) : socket(std::move(peer)) {}

		void close() {
			closing = true;
			asio::error_code ignored;
			socket.close(ignored);
			deadline.cancel();
		}

		void shutdown_send() {
			// A completed async_write can still have bytes queued in Winsock.
			// Send FIN and keep the read side alive until peer EOF or timeout.
			asio::error_code ec;
			socket.shutdown(tcp::socket::shutdown_send, ec);
			if (ec)
				close();
		}

		void finish() {
			if (closing)
				return;
			closing = true;
			// Flush queued packets, but do not let a stalled client hold up BF2.
			deadline.expires_after(std::chrono::seconds(1));
			deadline.async_wait([self = shared_from_this()](asio::error_code ec) {
				if (!ec)
					self->close();
			});
			if (pending.empty())
				shutdown_send();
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
						self->shutdown_send();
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
	while (_acceptor.is_open()) {
		auto peer = std::make_shared<connection>(co_await _acceptor.async_accept(asio::use_awaitable));
		if (!_acceptor.is_open())
			co_return;
		_peer = peer;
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
			asio::post(_ctx, [peer] { peer->finish(); });
			co_await peer->socket.async_wait(tcp::socket::wait_read, asio::use_awaitable);
		} catch (const std::exception&) {
			// Includes EOF, a cancelled read after a write error, and bad JSON.
		}
		peer->close();
		_debugger.detach();
	}
}

void debug_server::start()
{
	if (_runner.joinable())
		return;
	_ctx.restart();
	try {
		_acceptor = tcp::acceptor(_ctx, {asio::ip::address_v4::loopback(), 5678});
	} catch (const std::exception& e) {
		_debugger.detach();
		std::println(stderr, "Debugger listener failed: {}", e.what());
		return;
	}

	asio::co_spawn(_ctx, run(), [this](std::exception_ptr error) {
		_debugger.detach();
		if (error && _acceptor.is_open()) {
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
	if (_runner.joinable()) {
		// The console readers have posted their final output. Let the context
		// run until the listener and the last connection have both closed.
		asio::post(_ctx, [this] {
			asio::error_code ignored;
			_acceptor.close(ignored);
			if (auto peer = _peer.lock())
				peer->finish();
		});
		_runner.join();
	}
	_debugger.detach();
}
