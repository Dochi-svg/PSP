#pragma once

#include <atomic>
#include <string>
#include <thread>
#include "Common/Net/SocketCompat.h"

// Server UDP lokal (127.0.0.1:55355) untuk membaca/menulis memori PSP dari aplikasi pendamping
// di perangkat yang sama. Dijalankan otomatis dari __CheatInit dan dihentikan di __CheatShutdown.
class EmuLinkServer {
public:
	static EmuLinkServer &Instance();
	bool Start();
	void Stop();

private:
	EmuLinkServer() = default;
	~EmuLinkServer();
	void ServerLoop();

	std::atomic<bool> m_running{false};
	std::thread m_thread;
	SOCKET m_socket = INVALID_SOCKET;
	std::string m_gameHash;
	std::string m_discID;
};
