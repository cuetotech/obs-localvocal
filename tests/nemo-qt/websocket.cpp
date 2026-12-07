#include "../../src/asr/nemo-websocket.h"
#include <QCoreApplication>
#include <QTcpServer>
#include <QElapsedTimer>
#include <future>
#include <iostream>
#include <thread>
#include <stdexcept>
#include <memory>

using localvocal::asr::LoopbackWebSocket;
static void require(bool ok, const char *message)
{
	if (!ok) throw std::runtime_error(message);
}
static QByteArray read_until(QTcpSocket &s, const QByteArray &ending)
{
	QByteArray data;
	QElapsedTimer t;
	t.start();
	while (!data.contains(ending) && t.elapsed() < 2000) {
		if (!s.bytesAvailable()) s.waitForReadyRead(50);
		data += s.readAll();
	}
	require(data.contains(ending), "incomplete request");
	return data;
}
static QByteArray read_exact(QTcpSocket &s, qsizetype n)
{
	QByteArray data;
	QElapsedTimer t;
	t.start();
	while (data.size() < n && t.elapsed() < 2000) {
		if (!s.bytesAvailable()) s.waitForReadyRead(50);
		data += s.read(n - data.size());
	}
	require(data.size() == n, "short frame");
	return data;
}
static void write_all(QTcpSocket &s, const QByteArray &data)
{
	require(s.write(data) == data.size(), "server write");
	while (s.bytesToWrite()) require(s.waitForBytesWritten(2000), "server flush");
}
static QByteArray server_frame(int opcode, const QByteArray &payload, bool fin = true)
{
	require(payload.size() < 126, "fixture length");
	QByteArray frame;
	frame.append(static_cast<char>((fin ? 128 : 0) | opcode));
	frame.append(static_cast<char>(payload.size()));
	return frame + payload;
}
static void check_masked(QTcpSocket &s, int opcode, const QByteArray &expected)
{
	const auto header = read_exact(s, 2);
	require(static_cast<unsigned char>(header[0]) == (128 | opcode), "client opcode");
	require(static_cast<unsigned char>(header[1]) == (128 | expected.size()), "client mask/length");
	const auto mask = read_exact(s, 4);
	auto actual = read_exact(s, expected.size());
	for (qsizetype i = 0; i < actual.size(); ++i)
		actual[i] = static_cast<char>(actual[i] ^ mask[i % 4]);
	require(actual == expected, "client payload");
}
static LoopbackWebSocket::Read read_result(LoopbackWebSocket &ws, QByteArray &message)
{
	QElapsedTimer timer;
	timer.start();
	while (timer.elapsed() < 2000) {
		const auto state = ws.read(message, 20);
		if (state != LoopbackWebSocket::Read::Empty) return state;
	}
	throw std::runtime_error("fixture timeout");
}
static void test(bool bad_handshake)
{
	std::promise<quint16> port;
	std::promise<void> done;
	auto ready = port.get_future();
	auto completed = done.get_future();
	std::thread server([&] {
		try {
			QTcpServer listener;
			require(listener.listen(QHostAddress::LocalHost, 0), "fixture bind");
			port.set_value(listener.serverPort());
			require(listener.waitForNewConnection(2500), "fixture connect");
			std::unique_ptr<QTcpSocket> peer(listener.nextPendingConnection());
			require(peer != nullptr, "fixture peer");
			const auto request = read_until(*peer, "\r\n\r\n");
			require(request.startsWith("GET /v1/audio/transcriptions/realtime HTTP/1.1\r\n"), "path");
			QByteArray key;
			for (const auto &line : request.split('\n'))
				if (line.startsWith("Sec-WebSocket-Key: ")) key = line.mid(19).trimmed();
			require(!key.isEmpty(), "client key");
			const auto accept = bad_handshake ? QByteArray("wrong") :
				QCryptographicHash::hash(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11",
					QCryptographicHash::Sha1).toBase64();
			write_all(*peer, "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
				"Connection: Upgrade\r\nSec-WebSocket-Accept: " + accept + "\r\n\r\n");
			if (!bad_handshake) {
				check_masked(*peer, 2, QByteArray("\x00\xff\x12", 3));
				write_all(*peer, server_frame(1, "first", false) +
					server_frame(9, "ping") + server_frame(0, "second"));
				check_masked(*peer, 10, "ping");
				write_all(*peer, QByteArray("\x81\x81\0\0\0\0x", 7));
			}
			if (peer->state() == QAbstractSocket::ConnectedState)
				peer->waitForDisconnected(2000);
			done.set_value();
		} catch (...) {
			try { port.set_exception(std::current_exception()); } catch (...) {}
			try { done.set_exception(std::current_exception()); } catch (...) {}
		}
	});
	std::exception_ptr failure;
	try {
		LoopbackWebSocket client;
		require(client.open(ready.get()) != bad_handshake, "handshake validation");
		if (!bad_handshake) {
			require(client.send(2, QByteArray("\x00\xff\x12", 3)), "send binary");
			QByteArray message;
			require(read_result(client, message) == LoopbackWebSocket::Read::Text &&
				message == "firstsecond", "fragmented text/ping");
			require(read_result(client, message) == LoopbackWebSocket::Read::Failed,
				"masked server frame rejected");
		}
	} catch (...) { failure = std::current_exception(); }
	server.join();
	if (failure) std::rethrow_exception(failure);
	completed.get();
}
int main(int argc, char **argv)
{
	QCoreApplication app(argc, argv);
	try { test(false); test(true); }
	catch (const std::exception &e) { std::cerr << e.what() << '\n'; return 1; }
	std::cout << "NeMo loopback WebSocket fixtures passed\n";
	return 0;
}
