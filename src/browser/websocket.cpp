#include "browser/websocket.hpp"

#include "session/attachments.hpp"

#include <array>
#include <cctype>
#include <cstring>
#include <random>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#endif

namespace ed::ws {

// ---------------------------------------------------------------------------
//  Frames
// ---------------------------------------------------------------------------

std::string encode_frame(Opcode opcode, std::string_view payload, bool mask, uint32_t mask_key, bool fin) {
	std::string out;
	out.reserve(payload.size() + 14);
	out.push_back(static_cast<char>((fin ? 0x80 : 0x00) | static_cast<uint8_t>(opcode)));
	const uint8_t mask_bit = mask ? 0x80 : 0x00;
	const uint64_t n = payload.size();
	if (n < 126) {
		out.push_back(static_cast<char>(mask_bit | static_cast<uint8_t>(n)));
	} else if (n <= 0xFFFF) {
		out.push_back(static_cast<char>(mask_bit | 126));
		out.push_back(static_cast<char>((n >> 8) & 0xFF));
		out.push_back(static_cast<char>(n & 0xFF));
	} else {
		out.push_back(static_cast<char>(mask_bit | 127));
		for (int shift = 56; shift >= 0; shift -= 8) out.push_back(static_cast<char>((n >> shift) & 0xFF));
	}
	if (!mask) {
		out.append(payload);
		return out;
	}
	const std::array<uint8_t, 4> key = { static_cast<uint8_t>(mask_key >> 24), static_cast<uint8_t>(mask_key >> 16),
		static_cast<uint8_t>(mask_key >> 8), static_cast<uint8_t>(mask_key) };
	for (uint8_t k : key) out.push_back(static_cast<char>(k));
	const size_t start = out.size();
	out.append(payload);
	for (size_t i = 0; i < payload.size(); ++i) out[start + i] = static_cast<char>(static_cast<uint8_t>(out[start + i]) ^ key[i & 3]);
	return out;
}

bool FrameParser::next(Message& out) {
	while (!failed_) {
		const size_t available = buffer_.size() - offset_;
		if (available < 2) break;
		const auto* p = reinterpret_cast<const uint8_t*>(buffer_.data() + offset_);
		const bool fin = (p[0] & 0x80) != 0;
		const uint8_t op = p[0] & 0x0F;
		const bool masked = (p[1] & 0x80) != 0;
		uint64_t length = p[1] & 0x7F;
		size_t header = 2;
		if (length == 126) {
			if (available < 4) break;
			length = (static_cast<uint64_t>(p[2]) << 8) | p[3];
			header = 4;
		} else if (length == 127) {
			if (available < 10) break;
			length = 0;
			for (int i = 0; i < 8; ++i) length = (length << 8) | p[2 + i];
			header = 10;
		}
		if (length > max_message_) {
			fail("frame too large");
			break;
		}
		const size_t mask_len = masked ? 4 : 0;
		if (available < header + mask_len + length) break;
		std::string payload(buffer_.data() + offset_ + header + mask_len, static_cast<size_t>(length));
		if (masked) {
			const uint8_t* key = p + header;
			for (size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<char>(static_cast<uint8_t>(payload[i]) ^ key[i & 3]);
		}
		offset_ += header + mask_len + static_cast<size_t>(length);
		// the consumed bytes leave the buffer once they are a good part of it
		if (offset_ > 64 * 1024 && offset_ * 2 > buffer_.size()) {
			buffer_.erase(0, offset_);
			offset_ = 0;
		}
		switch (op) {
		case 0x8:
		case 0x9:
		case 0xA:
			if (!fin || payload.size() > 125) {
				fail("bad control frame");
				return false;
			}
			out.opcode = static_cast<Opcode>(op);
			out.payload = std::move(payload);
			return true;
		case 0x1:
		case 0x2:
			if (in_message_) {
				fail("a new message inside a fragmented one");
				return false;
			}
			if (fin) {
				out.opcode = static_cast<Opcode>(op);
				out.payload = std::move(payload);
				return true;
			}
			in_message_ = true;
			partial_opcode_ = static_cast<Opcode>(op);
			partial_ = std::move(payload);
			break;
		case 0x0:
			if (!in_message_) {
				fail("a continuation without a message");
				return false;
			}
			if (partial_.size() + payload.size() > max_message_) {
				fail("message too large");
				return false;
			}
			partial_.append(payload);
			if (fin) {
				in_message_ = false;
				out.opcode = partial_opcode_;
				out.payload = std::move(partial_);
				partial_.clear();
				return true;
			}
			break;
		default: fail("unknown opcode"); return false;
		}
	}
	if (offset_ == buffer_.size()) {
		buffer_.clear();
		offset_ = 0;
	}
	return false;
}

// ---------------------------------------------------------------------------
//  Handshake
// ---------------------------------------------------------------------------

std::optional<Url> parse_url(std::string_view url) {
	constexpr std::string_view kScheme = "ws://";
	if (!url.starts_with(kScheme)) return std::nullopt;
	url.remove_prefix(kScheme.size());
	const size_t slash = url.find('/');
	const std::string_view authority = url.substr(0, slash);
	Url out;
	out.path = slash == std::string_view::npos ? std::string("/") : std::string(url.substr(slash));
	std::string_view host = authority;
	if (!authority.empty() && authority.front() == '[') { // [::1]:9222
		const size_t close = authority.find(']');
		if (close == std::string_view::npos) return std::nullopt;
		host = authority.substr(1, close - 1);
		if (close + 1 < authority.size() && authority[close + 1] == ':') out.port = std::atoi(std::string(authority.substr(close + 2)).c_str());
	} else if (const size_t colon = authority.rfind(':'); colon != std::string_view::npos) {
		host = authority.substr(0, colon);
		out.port = std::atoi(std::string(authority.substr(colon + 1)).c_str());
	}
	if (host.empty() || out.port <= 0 || out.port > 65535) return std::nullopt;
	out.host = std::string(host);
	return out;
}

std::string sha1(std::string_view data) {
	uint32_t h[5] = { 0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u };
	std::string msg(data);
	const uint64_t bits = static_cast<uint64_t>(data.size()) * 8u;
	msg.push_back(static_cast<char>(0x80));
	while (msg.size() % 64 != 56) msg.push_back('\0');
	for (int shift = 56; shift >= 0; shift -= 8) msg.push_back(static_cast<char>((bits >> shift) & 0xFF));
	auto rol = [](uint32_t v, int n) { return (v << n) | (v >> (32 - n)); };
	for (size_t chunk = 0; chunk < msg.size(); chunk += 64) {
		uint32_t w[80];
		for (int i = 0; i < 16; ++i) {
			const auto* b = reinterpret_cast<const uint8_t*>(msg.data() + chunk + static_cast<size_t>(i) * 4);
			w[i] = (static_cast<uint32_t>(b[0]) << 24) | (static_cast<uint32_t>(b[1]) << 16) | (static_cast<uint32_t>(b[2]) << 8) | b[3];
		}
		for (int i = 16; i < 80; ++i) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
		uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
		for (int i = 0; i < 80; ++i) {
			uint32_t f, k;
			if (i < 20) f = (b & c) | (~b & d), k = 0x5A827999u;
			else if (i < 40) f = b ^ c ^ d, k = 0x6ED9EBA1u;
			else if (i < 60) f = (b & c) | (b & d) | (c & d), k = 0x8F1BBCDCu;
			else f = b ^ c ^ d, k = 0xCA62C1D6u;
			const uint32_t t = rol(a, 5) + f + e + k + w[i];
			e = d;
			d = c;
			c = rol(b, 30);
			b = a;
			a = t;
		}
		h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e;
	}
	std::string out;
	for (uint32_t v : h)
		for (int shift = 24; shift >= 0; shift -= 8) out.push_back(static_cast<char>((v >> shift) & 0xFF));
	return out;
}

std::string accept_key(std::string_view key) {
	return session::base64(sha1(std::string(key) + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"));
}

std::string handshake_request(const Url& url, std::string_view key) {
	const std::string host = url.host.find(':') != std::string::npos ? "[" + url.host + "]" : url.host;
	std::string out = "GET " + url.path + " HTTP/1.1\r\n";
	out += "Host: " + host + ":" + std::to_string(url.port) + "\r\n";
	out += "Upgrade: websocket\r\nConnection: Upgrade\r\n";
	out += "Sec-WebSocket-Key: " + std::string(key) + "\r\n";
	out += "Sec-WebSocket-Version: 13\r\n\r\n";
	return out;
}

namespace {
std::string lower(std::string_view s) {
	std::string out(s);
	for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	return out;
}
std::string_view trim(std::string_view s) {
	while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
	while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
	return s;
}
} // namespace

bool check_handshake(std::string_view head, std::string_view key, std::string& error) {
	const size_t eol = head.find("\r\n");
	const std::string_view status = head.substr(0, eol);
	if (!status.starts_with("HTTP/1.1 101") && !status.starts_with("HTTP/1.0 101")) {
		error = "the server refused the WebSocket: " + std::string(status);
		return false;
	}
	bool upgrade = false;
	std::string accept;
	size_t pos = eol == std::string_view::npos ? head.size() : eol + 2;
	while (pos < head.size()) {
		size_t end = head.find("\r\n", pos);
		if (end == std::string_view::npos) end = head.size();
		const std::string_view line = head.substr(pos, end - pos);
		pos = end + 2;
		const size_t colon = line.find(':');
		if (colon == std::string_view::npos) continue;
		const std::string name = lower(trim(line.substr(0, colon)));
		const std::string_view value = trim(line.substr(colon + 1));
		if (name == "upgrade" && lower(value) == "websocket") upgrade = true;
		if (name == "sec-websocket-accept") accept = std::string(value);
	}
	if (!upgrade) {
		error = "no Upgrade: websocket in the answer";
		return false;
	}
	if (accept != accept_key(key)) {
		error = "Sec-WebSocket-Accept does not match";
		return false;
	}
	return true;
}

// ---------------------------------------------------------------------------
//  The connection
// ---------------------------------------------------------------------------

namespace {
uint32_t random_u32() {
	static thread_local std::mt19937 rng{ std::random_device{}() };
	return rng();
}
} // namespace

struct WebSocket::Conn {
	net::socket_t socket = net::invalid_socket();
	std::mutex send_mutex;
	std::atomic<bool> open{ false }, closing{ false }, quiet{ false };
	std::function<void(std::string)> on_message;
	std::function<void()> on_closed;
	~Conn() { net::close_socket(socket); } // the last one to let go (the reader, or the owner after it)
	bool send_frame(Opcode opcode, std::string_view payload) {
		const std::string frame = encode_frame(opcode, payload, true, random_u32());
		std::lock_guard lock(send_mutex);
		if (socket == net::invalid_socket()) return false;
		return net::send_all(socket, frame);
	}
};

WebSocket::~WebSocket() { close(); }

bool WebSocket::is_open() const {
	std::lock_guard lock(mutex_);
	return conn_ && conn_->open && !conn_->closing;
}

bool WebSocket::connect(const std::string& url, std::string& error) {
	close();
	const auto parsed = parse_url(url);
	if (!parsed) {
		error = "not a ws:// URL: " + url;
		return false;
	}
	auto conn = std::make_shared<Conn>();
	conn->socket = net::connect_tcp(parsed->host, parsed->port, error);
	if (conn->socket == net::invalid_socket()) return false;
	{
		int one = 1;
		::setsockopt(conn->socket, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one));
	}
	std::string raw_key(16, '\0');
	for (char& c : raw_key) c = static_cast<char>(random_u32() & 0xFF);
	const std::string key = session::base64(raw_key);
	if (!net::send_all(conn->socket, handshake_request(*parsed, key))) {
		error = "cannot send the handshake";
		return false;
	}
	std::string head;
	char buffer[4096];
	size_t end = std::string::npos;
	while ((end = head.find("\r\n\r\n")) == std::string::npos) {
		const long n = net::recv_some(conn->socket, buffer, sizeof(buffer));
		if (n <= 0 || head.size() > 64 * 1024) {
			error = "the server closed during the handshake";
			return false;
		}
		head.append(buffer, static_cast<size_t>(n));
	}
	if (!check_handshake(std::string_view(head).substr(0, end + 2), key, error)) return false;
	conn->on_message = on_message;
	conn->on_closed = on_closed;
	conn->open = true;
	std::lock_guard lock(mutex_);
	conn_ = conn;
	reader_ = std::thread([conn, leftover = head.substr(end + 4)]() mutable { read_loop(conn, std::move(leftover)); });
	return true;
}

void WebSocket::read_loop(const std::shared_ptr<Conn>& conn, std::string leftover) {
	FrameParser parser;
	parser.feed(leftover);
	std::string buffer(256 * 1024, '\0');
	bool done = false;
	while (!done && !conn->quiet) {
		FrameParser::Message message;
		while (!conn->quiet && parser.next(message)) {
			switch (message.opcode) {
			case Opcode::Text:
			case Opcode::Binary:
				if (conn->on_message) conn->on_message(std::move(message.payload));
				break;
			case Opcode::Ping: conn->send_frame(Opcode::Pong, message.payload); break;
			case Opcode::Close:
				if (!conn->closing) conn->send_frame(Opcode::Close, message.payload.substr(0, 2));
				done = true;
				break;
			default: break;
			}
			if (done) break;
		}
		if (done || parser.failed() || conn->quiet) break;
		const long n = net::recv_some(conn->socket, buffer.data(), buffer.size());
		if (n <= 0) break;
		parser.feed(std::string_view(buffer.data(), static_cast<size_t>(n)));
	}
	conn->open = false;
	if (!conn->quiet && conn->on_closed) conn->on_closed();
	// the callbacks (and what they hold) go with the last share of the connection
}

bool WebSocket::send_text(std::string_view text) {
	std::shared_ptr<Conn> conn;
	{
		std::lock_guard lock(mutex_);
		conn = conn_;
	}
	if (!conn || !conn->open || conn->closing) return false;
	return conn->send_frame(Opcode::Text, text);
}

void WebSocket::silence() {
	std::lock_guard lock(mutex_);
	if (conn_) conn_->quiet = true;
}

void WebSocket::close() {
	std::shared_ptr<Conn> conn;
	std::thread reader;
	{
		std::lock_guard lock(mutex_);
		conn = std::move(conn_);
		conn_.reset();
		reader = std::move(reader_);
	}
	if (conn) {
		if (conn->open && !conn->closing.exchange(true)) conn->send_frame(Opcode::Close, std::string("\x03\xE8", 2)); // 1000: normal
		conn->closing = true;
		// wakes the reader's recv (WinSock as well); the socket is closed once the reader let go of it
		net::shutdown_both(conn->socket);
	}
	if (reader.joinable()) {
		if (reader.get_id() == std::this_thread::get_id()) reader.detach(); // its loop ends after this callback
		else reader.join();
	}
}

} // namespace ed::ws
