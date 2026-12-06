#pragma once
// Minimal bounded RFC6455 client for the pinned, keyless loopback service only.
// QtNetwork is in the OBS Qt base bundle; no second ggml or CUDA library in OBS.
#include "nemo-contract.h"
#include <QByteArray>
#include <QCryptographicHash>
#include <QElapsedTimer>
#include <QHostAddress>
#include <QNetworkProxy>
#include <QRandomGenerator>
#include <QTcpSocket>

namespace localvocal::asr {
class LoopbackWebSocket {
	QTcpSocket socket_;
	QByteArray rx_, fragments_;
	bool fragmented_ = false;
	bool failed_ = false;
	static QByteArray random_bytes(int size)
	{
		QByteArray result(size, '\0');
		for (int i = 0; i < size; ++i)
			result[i] = static_cast<char>(QRandomGenerator::system()->generate() & 255u);
		return result;
	}
	bool write_all(const QByteArray &data)
	{
		if (socket_.write(data) != data.size()) return false;
		QElapsedTimer timer;
		timer.start();
		while (socket_.bytesToWrite() > 0) {
			const auto left = 500 - timer.elapsed();
			if (left <= 0 || !socket_.waitForBytesWritten(static_cast<int>(left))) return false;
		}
		return true;
	}
	bool read_bytes(int wait_ms)
	{
		if (!socket_.bytesAvailable() && wait_ms > 0)
			socket_.waitForReadyRead(wait_ms);
		rx_.append(socket_.readAll());
		return socket_.state() == QAbstractSocket::ConnectedState &&
		       rx_.size() <= static_cast<qsizetype>(max_message + 16);
	}
public:
	enum class Read { Empty, Text, Failed };
	bool open(unsigned short port)
	{
		socket_.setProxy(QNetworkProxy::NoProxy);
		socket_.setReadBufferSize(static_cast<qint64>(max_message + 16));
		socket_.connectToHost(QHostAddress(QHostAddress::LocalHost), port);
		if (!socket_.waitForConnected(1500)) return false;
		socket_.setSocketOption(QAbstractSocket::LowDelayOption, 1);
		const auto key = random_bytes(16).toBase64();
		const QByteArray request = "GET /v1/audio/transcriptions/realtime HTTP/1.1\r\nHost: 127.0.0.1:" +
			QByteArray::number(port) + "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
			"Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: " + key + "\r\n\r\n";
		if (!write_all(request)) return false;
		QElapsedTimer timer;
		timer.start();
		qsizetype end = -1;
		while ((end = rx_.indexOf("\r\n\r\n")) < 0) {
			if (timer.elapsed() >= 1500 || !read_bytes(30) || rx_.size() > 16384) return false;
		}
		if (end > 16384) return false;
		const auto headers = rx_.left(end).split('\n');
		rx_.remove(0, end + 4);
		if (headers.isEmpty() ||
		    !(headers.first().startsWith("HTTP/1.1 101 ") || headers.first().trimmed() == "HTTP/1.1 101"))
			return false;
		const auto expected = QCryptographicHash::hash(
			key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11", QCryptographicHash::Sha1).toBase64();
		bool upgrade = false, connection = false, accept = false;
		for (const auto &line : headers) {
			const auto i = line.indexOf(':');
			if (i < 0) continue;
			const auto name = line.left(i).trimmed().toLower();
			const auto value = line.mid(i + 1).trimmed();
			if (name == "upgrade") upgrade = value.toLower() == "websocket";
			if (name == "connection") {
				for (const auto &token : value.toLower().split(','))
					if (token.trimmed() == "upgrade") connection = true;
			}
			if (name == "sec-websocket-accept") accept = value == expected;
			if (name == "sec-websocket-extensions" || name == "sec-websocket-protocol")
				return false;
		}
		return upgrade && connection && accept;
	}
	bool send(unsigned char opcode, const QByteArray &payload)
	{
		if (payload.size() > 65535 || (opcode >= 8 && payload.size() > 125)) return false;
		QByteArray frame;
		frame.append(static_cast<char>(0x80 | opcode));
		if (payload.size() < 126) frame.append(static_cast<char>(0x80 | payload.size()));
		else {
			frame.append(static_cast<char>(0x80 | 126));
			frame.append(static_cast<char>((payload.size() >> 8) & 255));
			frame.append(static_cast<char>(payload.size() & 255));
		}
		const auto mask = random_bytes(4);
		frame += mask;
		for (qsizetype i = 0; i < payload.size(); ++i)
			frame.append(static_cast<char>(payload[i] ^ mask[i % 4]));
		return write_all(frame);
	}
	Read read(QByteArray &message, int wait_ms = 0)
	{
		if (failed_) return Read::Failed;
		if (!read_bytes(wait_ms)) return Read::Failed;
		for (int iterations = 0; iterations < 64; ++iterations) {
			if (rx_.size() < 2) return Read::Empty;
			const auto b0 = static_cast<unsigned char>(rx_[0]);
			const auto b1 = static_cast<unsigned char>(rx_[1]);
			const bool fin = (b0 & 0x80) != 0;
			const unsigned char opcode = b0 & 15;
			if ((b0 & 0x70) || (b1 & 0x80)) return Read::Failed; // no extensions, server unmasked
			uint64_t len = b1 & 127;
			qsizetype offset = 2;
			if (len == 126 || len == 127) {
				const int bytes = len == 126 ? 2 : 8;
				if (rx_.size() < 2 + bytes) return Read::Empty;
				len = 0;
				for (int i = 0; i < bytes; ++i)
					len = (len << 8) | static_cast<unsigned char>(rx_[2 + i]);
				offset += bytes;
				if ((bytes == 2 && len < 126) || (bytes == 8 && len < 65536)) return Read::Failed;
			}
			if (len > max_message || (opcode >= 8 && (!fin || len > 125))) return Read::Failed;
			const auto count = static_cast<qsizetype>(len);
			if (rx_.size() - offset < count) return Read::Empty;
			const auto data = rx_.mid(offset, count);
			rx_.remove(0, offset + count);
			if (opcode == 8) return Read::Failed;
			if (opcode == 9) {
				if (!send(10, data)) return Read::Failed;
				continue;
			}
			if (opcode == 10) continue;
			if (opcode == 1 && !fragmented_) {
				fragments_ = data;
				fragmented_ = !fin;
			} else if (opcode == 0 && fragmented_) {
				if (fragments_.size() + data.size() > static_cast<qsizetype>(max_message))
					return Read::Failed;
				fragments_ += data;
				fragmented_ = !fin;
			} else return Read::Failed;
			if (fin) {
				message = fragments_;
				fragments_.clear();
				return Read::Text;
			}
		}
		return Read::Empty;
	}
	~LoopbackWebSocket() { socket_.abort(); }
};
}
