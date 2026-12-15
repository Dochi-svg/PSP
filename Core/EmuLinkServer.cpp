#include <algorithm>
#include <cstring>
#include <vector>

#include "Common/Crypto/md5.h"
#include "Common/Log.h"
#include "Common/TimeUtil.h"
#include "Core/EmuLinkServer.h"
#include "Core/ELF/ParamSFO.h"
#include "Core/FileSystems/MetaFileSystem.h"
#include "Core/MemMap.h"
#include "Core/MIPS/MIPS.h"
#include "Core/System.h"

#if !PPSSPP_PLATFORM(WINDOWS)
#include <sys/select.h>
#endif

static constexpr int EMULINK_PORT = 55355;
static constexpr u32 MAX_PAYLOAD = 4096;

// Tulis ke memori PSP dan batalkan cache JIT (penting bila yang ditulis adalah kode).
static void WriteGuest(u32 address, const u8 *data, u32 size) {
	Memory::MemcpyUnchecked(address, data, size);
	if (currentMIPS) {
		const u32 aligned = address & ~3u;
		const u32 alignedSize = (address + size - aligned + 3) & ~3u;
		currentMIPS->InvalidateICacheRangeDeferred(aligned, alignedSize);
	}
}

EmuLinkServer &EmuLinkServer::Instance() {
	static EmuLinkServer instance;
	return instance;
}

EmuLinkServer::~EmuLinkServer() {
	Stop();
}

bool EmuLinkServer::Start() {
	if (m_running)
		return true;

	m_socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (m_socket == INVALID_SOCKET) {
		ERROR_LOG(Log::System, "EmuLinkServer: Failed to create socket");
		return false;
	}

#if PPSSPP_PLATFORM(WINDOWS)
	unsigned long nonblocking = 1;
	ioctlsocket(m_socket, FIONBIO, &nonblocking);
#else
	fcntl(m_socket, F_SETFL, O_NONBLOCK);
#endif

	// Hanya loopback: klien berjalan di perangkat yang sama, jadi jaringan luar tidak perlu bisa
	// membaca atau menulis memori game.
	sockaddr_in addr{};
	addr.sin_family = AF_INET;
	addr.sin_port = htons(EMULINK_PORT);
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

	if (bind(m_socket, (sockaddr *)&addr, sizeof(addr)) < 0) {
		ERROR_LOG(Log::System, "EmuLinkServer: Failed to bind to port %d", EMULINK_PORT);
		closesocket(m_socket);
		m_socket = INVALID_SOCKET;
		return false;
	}

	// Disimpan sekarang supaya thread server tidak menyentuh g_paramSFO.
	m_discID = g_paramSFO.GetValueString("DISC_ID");

	// Hash EBOOT.BIN for EMLKV2 handshake (partial hash — executable only, not full ISO)
	m_gameHash.clear();
	{
		std::vector<u8> ebootData;
		if (pspFileSystem.ReadEntireFile("disc0:/PSP_GAME/SYSDIR/EBOOT.BIN", ebootData, true) >= 0 && !ebootData.empty()) {
			unsigned char digest[16];
			ppsspp_md5(ebootData.data(), (int)ebootData.size(), digest);
			char hex[33];
			for (int i = 0; i < 16; i++)
				snprintf(hex + i * 2, 3, "%02x", digest[i]);
			m_gameHash = hex;
			INFO_LOG(Log::System, "EmuLinkServer: EBOOT.BIN hash: %s (%zu bytes)", m_gameHash.c_str(), ebootData.size());
		}
	}

	m_running = true;
	m_thread = std::thread(&EmuLinkServer::ServerLoop, this);
	INFO_LOG(Log::System, "EmuLinkServer: Started on 127.0.0.1:%d", EMULINK_PORT);
	return true;
}

void EmuLinkServer::Stop() {
	if (!m_running)
		return;

	// Hentikan thread dulu (loop memakai select dengan timeout, jadi cepat keluar), baru tutup socket.
	m_running = false;
	if (m_thread.joinable())
		m_thread.join();

	if (m_socket != INVALID_SOCKET) {
		closesocket(m_socket);
		m_socket = INVALID_SOCKET;
	}

	m_gameHash.clear();
	m_discID.clear();

	INFO_LOG(Log::System, "EmuLinkServer: Stopped");
}

void EmuLinkServer::ServerLoop() {
	u8 packet_buffer[8 + MAX_PAYLOAD];
	u8 memory_buffer[MAX_PAYLOAD];
	std::vector<u8> response(65000);

	while (m_running) {
		fd_set rfds;
		FD_ZERO(&rfds);
		FD_SET(m_socket, &rfds);
		timeval tv;
		tv.tv_sec = 0;
		tv.tv_usec = 100 * 1000;
#if PPSSPP_PLATFORM(WINDOWS)
		const int nfds = 0;  // diabaikan di Windows
#else
		const int nfds = (int)m_socket + 1;
#endif
		if (select(nfds, &rfds, nullptr, nullptr, &tv) <= 0)
			continue;

		sockaddr_in sender{};
		socklen_t senderLen = sizeof(sender);
		int received = recvfrom(m_socket, (char *)packet_buffer, sizeof(packet_buffer),
		                        0, (sockaddr *)&sender, &senderLen);
		if (received <= 0)
			continue;

		// EMLKV2 handshake
		if (received == 6 && std::memcmp(packet_buffer, "EMLKV2", 6) == 0) {
			char json[512];
			snprintf(json, sizeof(json),
				"{\"emulator\":\"ppsspp\",\"game_id\":\"%s\",\"game_hash\":\"%s\",\"platform\":\"PSP\"}",
				m_discID.c_str(), m_gameHash.c_str());
			sendto(m_socket, json, strlen(json), 0, (sockaddr *)&sender, senderLen);
			INFO_LOG(Log::System, "EmuLinkServer: V2 handshake: %s", json);
			continue;
		}

		// Memori hanya disentuh selagi game berjalan.
		if (!Memory::IsActive())
			continue;

		// Batch read: "EL" magic (0x45, 0x4C) + count + entries
		if (received >= 4 &&
		    packet_buffer[0] == 0x45 && packet_buffer[1] == 0x4C) {
			uint16_t count;
			std::memcpy(&count, packet_buffer + 2, 2);
			if (count > 0 && count <= 256 && received >= (int)(4 + count * 8)) {
				int resp_off = 4;
				uint16_t actual = 0;
				response[0] = 0x45;
				response[1] = 0x4C;

				for (uint16_t i = 0; i < count; i++) {
					u32 addr, size;
					std::memcpy(&addr, packet_buffer + 4 + i * 8, 4);
					std::memcpy(&size, packet_buffer + 4 + i * 8 + 4, 4);
					if (size > MAX_PAYLOAD) size = MAX_PAYLOAD;

					if (Memory::IsValidRange(addr, size) &&
					    resp_off + 2 + (int)size <= (int)response.size()) {
						u16 len16 = static_cast<u16>(size);
						std::memcpy(response.data() + resp_off, &len16, 2);
						resp_off += 2;
						Memory::MemcpyUnchecked(response.data() + resp_off, addr, size);
						resp_off += size;
						actual++;
					} else if (resp_off + 2 <= (int)response.size()) {
						response[resp_off++] = 0;
						response[resp_off++] = 0;
						actual++;
					} else {
						break;
					}
				}

				response[2] = actual & 0xFF;
				response[3] = (actual >> 8) & 0xFF;

				sendto(m_socket, (const char *)response.data(), resp_off, 0,
				       (sockaddr *)&sender, senderLen);
				continue;
			}
		}

		if (received >= 8) {
			u32 address, size;
			std::memcpy(&address, packet_buffer, 4);
			std::memcpy(&size, packet_buffer + 4, 4);

			if (received == 8 && size > 0 && size <= MAX_PAYLOAD) {
				// READ request
				if (Memory::IsValidRange(address, size)) {
					Memory::MemcpyUnchecked(memory_buffer, address, size);
					sendto(m_socket, (const char *)memory_buffer, size, 0,
					       (sockaddr *)&sender, senderLen);
				}
			} else if (received > 8) {
				// WRITE request
				u32 data_len = (u32)(received - 8);
				u32 write_size = std::min(size, data_len);
				if (write_size > MAX_PAYLOAD)
					write_size = MAX_PAYLOAD;
				if (write_size > 0 && Memory::IsValidRange(address, write_size)) {
					WriteGuest(address, packet_buffer + 8, write_size);
				}
			}
		}
	}
}
