/*
 *   Copyright (C) 2015,2016,2017,2018,2020,2021,2023,2025,2026 by Jonathan Naylor G4KLX
 *   Copyright (C) 2025,2026 by Adrian Musceac YO8RZZ
 *
 *   This program is free software; you can redistribute it and/or modify
 *   it under the terms of the GNU General Public License as published by
 *   the Free Software Foundation; either version 2 of the License, or
 *   (at your option) any later version.
 *
 *   This program is distributed in the hope that it will be useful,
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *   GNU General Public License for more details.
 *
 *   You should have received a copy of the GNU General Public License
 *   along with this program; if not, write to the Free Software
 *   Foundation, Inc., 675 Mass Ave, Cambridge, MA 02139, USA.
 */

#include "DMRNetwork.h"

#include "StopWatch.h"
#include "SHA256.h"
#include "Utils.h"
#include "Log.h"

#include <cstdio>
#include <cassert>

const unsigned int BUFFER_LENGTH = 500U;

const unsigned int HOMEBREW_DATA_PACKET_LENGTH = 55U;
const unsigned int HOMEBREW_TRUNKING_DATA_PACKET_LENGTH = 71U; // DMRD with 16 byte UUID extension

// Structured companion to the existing free-text WriteJSONStatus() calls
// below -- operators (and WPSD's own dashboard) need to know *why* a
// network won't connect at a glance, not just that it's disconnected.
// "auth" specifically means the master rejected the RPTK authorisation
// response, i.e. the configured password is wrong -- by far the most
// common real-world support issue. reason values mirror where in the
// login handshake (or afterwards) the master pushed back:
//   "login"   MSTNAK to the initial RPTL -- ID not recognised/permitted
//   "auth"    MSTNAK to RPTK -- wrong password
//   "config"  MSTNAK to RPTC/RPTO -- master rejected the declared config
//             (e.g. this ID is already connected elsewhere)
//   "session" MSTNAK while already RUNNING -- an established session was
//             dropped/rejected; not necessarily a misconfiguration
//   "closed"  MSTCL -- the master explicitly closed the connection
//   "timeout" no response at all -- host/port unreachable or firewalled,
//             not a credentials problem
static void writeJSONLinkFailed(const std::string& name, const std::string& reason)
{
	nlohmann::json json;

	json["timestamp"] = CUtils::createTimestamp();
	json["action"]    = "failed";
	json["reason"]    = reason;
	json["network"]   = name;

	WriteJSON("link", json, true);
}

CDMRNetwork::CDMRNetwork(const std::string& address, unsigned short port, unsigned short local, unsigned int id, const std::string& password, const std::string& name, bool location, bool debug, bool trunkingEnabled) :
m_addr(),
m_addrLen(0U),
m_id(nullptr),
m_password(password),
m_name(name),
m_location(location),
m_debug(debug),
m_socket(local),
m_enabled(false),
m_status(STATUS::WAITING_CONNECT),
m_retryTimer(1000U, 10U),
m_timeoutTimer(1000U, 60U),
m_buffer(nullptr),
m_salt(nullptr),
m_rxData(1000U, "DMR Network"),
m_options(),
m_configData(nullptr),
m_configLen(0U),
m_beacon(false),
m_trunkingEnabled(trunkingEnabled)
{
	assert(!address.empty());
	assert(port > 0U);
	assert(id > 1000U);
	assert(!password.empty());

	if (CUDPSocket::lookup(address, port, m_addr, m_addrLen) != 0)
		m_addrLen = 0U;

	m_buffer   = new unsigned char[BUFFER_LENGTH];
	m_salt     = new unsigned char[sizeof(uint32_t)];
	m_id       = new uint8_t[4U];

	m_id[0U] = id >> 24;
	m_id[1U] = id >> 16;
	m_id[2U] = id >> 8;
	m_id[3U] = id >> 0;

	CStopWatch stopWatch;
	::srand((unsigned int)stopWatch.start());
}

CDMRNetwork::~CDMRNetwork()
{
	delete[] m_buffer;
	delete[] m_salt;
	delete[] m_id;
	delete[] m_configData;
}

void CDMRNetwork::setOptions(const std::string& options)
{
	m_options = options;
}

void CDMRNetwork::setConfig(const unsigned char* data, unsigned int len)
{
	delete[] m_configData;
	m_configData = new unsigned char[len];
	::memcpy(m_configData, data, len);

	m_configLen = len;
}

bool CDMRNetwork::open()
{
	if (m_addrLen == 0U) {
		LogError("%s, Could not lookup the address of the master", m_name.c_str());
		writeJSONLinkFailed(m_name, "lookup");
		return false;
	}

	LogMessage("%s, Opening DMR Network", m_name.c_str());
	WriteJSONStatus("Opening DMR Network: " + m_name);

	bool ret = m_socket.open(m_addr);
	if (!ret)
		return false;

	m_status = STATUS::WAITING_CONNECT;
	m_timeoutTimer.stop();
	m_retryTimer.start();

	return true;
}

void CDMRNetwork::enable(bool enabled)
{
	if (!enabled && m_enabled)
		m_rxData.clear();

	m_enabled = enabled;
}

bool CDMRNetwork::read(CDMRData& data)
{
	if (m_status != STATUS::RUNNING)
		return false;

	if (m_rxData.isEmpty())
		return false;

	unsigned char length = 0U;

	m_rxData.getData(&length, 1U);
	m_rxData.getData(m_buffer, length);

	if ((::memcmp(m_buffer, "DMRT", 4U) == 0) && m_trunkingEnabled) { // DMRT protocol messages
		if (data.setMessage(m_buffer, length))
			return true;

		return false;
	}

	// Is this a data packet?
	if (::memcmp(m_buffer, "DMRD", 4U) != 0)
		return false;

	unsigned char seqNo = m_buffer[4U];

	unsigned int srcId = (m_buffer[5U] << 16) | (m_buffer[6U] << 8) | (m_buffer[7U] << 0);

	unsigned int dstId = (m_buffer[8U] << 16) | (m_buffer[9U] << 8) | (m_buffer[10U] << 0);

	unsigned int slotNo = (m_buffer[15U] & 0x80U) == 0x80U ? 2U : 1U;

	FLCO flco = (m_buffer[15U] & 0x40U) == 0x40U ? FLCO::USER_USER : FLCO::GROUP;

	unsigned int streamId;
	::memcpy(&streamId, m_buffer + 16U, 4U);

	unsigned char ber  = m_buffer[53U];

	unsigned char rssi = m_buffer[54U];

	data.setSeqNo(seqNo);
	data.setSlotNo(slotNo);
	data.setSrcId(srcId);
	data.setDstId(dstId);
	data.setFLCO(flco);
	data.setStreamId(streamId);
	data.setBER(ber);
	data.setRSSI(rssi);

	bool dataSync = (m_buffer[15U] & 0x20U) == 0x20U;
	bool voiceSync = (m_buffer[15U] & 0x10U) == 0x10U;

	if (dataSync) {
		unsigned char dataType = m_buffer[15U] & 0x0FU;
		data.setData(m_buffer + 20U);
		data.setDataType(dataType);
		data.setN(0U);
	} else if (voiceSync) {
		data.setData(m_buffer + 20U);
		data.setDataType(DT_VOICE_SYNC);
		data.setN(0U);
	} else {
		unsigned char n = m_buffer[15U] & 0x0FU;
		data.setData(m_buffer + 20U);
		data.setDataType(DT_VOICE);
		data.setN(n);
	}

	if ((length == HOMEBREW_TRUNKING_DATA_PACKET_LENGTH) && m_trunkingEnabled) {
		unsigned char uuid[16];
		::memset(uuid, 0, 16U);
		::memcpy(uuid, m_buffer + 55U, 16U);
		data.setUUID(uuid);
	}

	return true;
}

bool CDMRNetwork::write(const CDMRData& data)
{
	if (m_status != STATUS::RUNNING)
		return false;

	if (data.getMessageFlag() && m_trunkingEnabled) { // used by the DMRT protocol messages
		unsigned int message_size = data.getMessageSize();
		if ((message_size < 1U) || (message_size > 255U))
			return false;

		unsigned char buffer[255U];
		::memset(buffer, 0x00U, 255U);
		unsigned int length = data.getMessage(buffer);

		if (m_debug)
			CUtils::dump(1U, "Message to Network Transmitted", buffer, length);

		write(buffer, length);
		return true;
	}

	const unsigned int buffer_size = m_trunkingEnabled ? HOMEBREW_TRUNKING_DATA_PACKET_LENGTH : HOMEBREW_DATA_PACKET_LENGTH;
	unsigned char buffer[HOMEBREW_TRUNKING_DATA_PACKET_LENGTH];
	::memset(buffer, 0x00U, HOMEBREW_TRUNKING_DATA_PACKET_LENGTH);

	buffer[0U]  = 'D';
	buffer[1U]  = 'M';
	buffer[2U]  = 'R';
	buffer[3U]  = 'D';

	unsigned int srcId = data.getSrcId();
	buffer[5U]  = srcId >> 16;
	buffer[6U]  = srcId >> 8;
	buffer[7U]  = srcId >> 0;

	unsigned int dstId = data.getDstId();
	buffer[8U]  = dstId >> 16;
	buffer[9U]  = dstId >> 8;
	buffer[10U] = dstId >> 0;

	::memcpy(buffer + 11U, m_id, 4U);

	unsigned int slotNo = data.getSlotNo();

	buffer[15U] = slotNo == 1U ? 0x00U : 0x80U;

	FLCO flco = data.getFLCO();
	buffer[15U] |= flco == FLCO::GROUP ? 0x00U : 0x40U;

	unsigned char dataType = data.getDataType();
	if (dataType == DT_VOICE_SYNC) {
		buffer[15U] |= 0x10U;
	} else if (dataType == DT_VOICE) {
		buffer[15U] |= data.getN();
	} else {
		buffer[15U] |= (0x20U | dataType);
	}

	buffer[4U] = data.getSeqNo();

	unsigned int streamId = data.getStreamId();
	::memcpy(buffer + 16U, &streamId, 4U);

	data.getData(buffer + 20U);

	buffer[53U] = data.getBER();

	buffer[54U] = data.getRSSI();

	if (m_trunkingEnabled) {
		unsigned char uuid[16U];
		data.getUUID(uuid);
		::memcpy(buffer + 55U, uuid, 16U);
	}

	write(buffer, buffer_size);

	return true;
}

bool CDMRNetwork::writeRadioPosition(const unsigned char* data, unsigned int length)
{
	if (m_status != STATUS::RUNNING)
		return false;

	if (!m_location)
		return false;

	if (length < 4U || length > 46U)
		return false;

	unsigned char buffer[50U];

	::memcpy(buffer + 0U, "DMRG", 4U);

	::memcpy(buffer + 4U, m_id, 4U);

	::memcpy(buffer + 8U, data + 4U, length - 4U);

	return write(buffer, length);
}

bool CDMRNetwork::writeTalkerAlias(const unsigned char* data, unsigned int length)
{
	if (m_status != STATUS::RUNNING)
		return false;

	if (length < 4U || length > 46U)
		return false;

	unsigned char buffer[50U];

	::memcpy(buffer + 0U, "DMRA", 4U);

	::memcpy(buffer + 4U, m_id, 4U);

	::memcpy(buffer + 8U, data + 4U, length - 4U);

	return write(buffer, length);
}

bool CDMRNetwork::writeHomePosition(float latitude, float longitude)
{
	if (m_status != STATUS::RUNNING)
		return false;

	if (!m_location)
		return false;

	char buffer[50U];
	if(m_trunkingEnabled)
		::memcpy(buffer + 0U, "DTCG", 4U);
	else
		::memcpy(buffer + 0U, "RPTG", 4U);

	::memcpy(buffer + 4U, m_id, 4U);

	::sprintf(buffer + 8U, "%+08.4f%+09.4f", latitude, longitude);

	return write((unsigned char*)buffer, 25U);
}

bool CDMRNetwork::isConnected() const
{
	return m_status == STATUS::RUNNING;
}

std::string const CDMRNetwork::getName() const
{
	return m_name;
}

void CDMRNetwork::close(bool sayGoodbye)
{
	LogMessage("%s, Closing DMR Network", m_name.c_str());

	if (sayGoodbye && (m_status == STATUS::RUNNING)) {
		unsigned char buffer[9U];
		if (m_trunkingEnabled)
			::memcpy(buffer + 0U, "DTCCL", 5U);
		else
			::memcpy(buffer + 0U, "RPTCL", 5U);
		::memcpy(buffer + 5U, m_id, 4U);
		write(buffer, 9U);
	}

	m_socket.close();

	m_retryTimer.stop();
	m_timeoutTimer.stop();
}

void CDMRNetwork::clock(unsigned int ms)
{
	if (m_status == STATUS::WAITING_CONNECT) {
		m_retryTimer.clock(ms);
		if (m_retryTimer.isRunning() && m_retryTimer.hasExpired()) {
			bool ret = writeLogin();
			if (!ret)
				return;

			m_status = STATUS::WAITING_LOGIN;
			m_timeoutTimer.start();
			m_retryTimer.start();
		}

		return;
	}

	sockaddr_storage address;
	unsigned int addrlen;
	int length = m_socket.read(m_buffer, BUFFER_LENGTH, address, addrlen);
	if (length < 0) {
		LogError("%s, Socket has failed, retrying connection to the master", m_name.c_str());
		writeJSONLinkFailed(m_name, "socket");
		close(false);
		open();
		return;
	}

	if (m_debug && length > 0)
		CUtils::dump(1U, "Network Received", m_buffer, length);

	if (length > 0 && CUDPSocket::match(m_addr, address)) {
		if ((::memcmp(m_buffer, "DMRT", 4U) == 0) && (length <= 255) && m_trunkingEnabled && m_enabled) {
			unsigned char len = length;
			m_rxData.addData(&len, 1U);
			m_rxData.addData(m_buffer, len);
		} else if (::memcmp(m_buffer, "DMRD", 4U) == 0) {
			if (m_debug)
				CUtils::dump(1U, "Network Received", m_buffer, length);

			if (m_enabled) {
				// Convert original 53 byte DMRD data to 55 byte DMRD data
				if (length == (HOMEBREW_DATA_PACKET_LENGTH - 2U)) {
					m_buffer[53U] = 0U;
					m_buffer[54U] = 0U;
					length = HOMEBREW_DATA_PACKET_LENGTH;
				}

				if ((length == HOMEBREW_DATA_PACKET_LENGTH) || (length == HOMEBREW_TRUNKING_DATA_PACKET_LENGTH)) {
					unsigned char len = length;
					m_rxData.addData(&len, 1U);
					m_rxData.addData(m_buffer, len);
				}
			}
		} else if (::memcmp(m_buffer, "MSTNAK",  6U) == 0) {
			if (m_status == STATUS::RUNNING) {
				LogWarning("%s, Login to the master has failed, retrying login ...", m_name.c_str());
				WriteJSONStatus("Failed login into DMR Network: " + m_name);
				writeJSONLinkFailed(m_name, "session");
				m_status = STATUS::WAITING_LOGIN;
				m_timeoutTimer.start();
				m_retryTimer.start();
			} else {
				/* Once the modem death spiral has been prevented in Modem.cpp
				   the Network sometimes times out and reaches here.
				   We want it to reconnect so... */
				LogError("%s, Login to the master has failed, retrying network ...", m_name.c_str());
				WriteJSONStatus("Failed login into DMR Network: " + m_name);
				// Which handshake stage got NAK'd tells us why: a rejection
				// during WAITING_AUTHORISATION means the master didn't
				// accept our hashed password -- almost always a wrong
				// DMR Network password in the .ini, the single most common
				// real-world support issue this is meant to surface.
				writeJSONLinkFailed(m_name, m_status == STATUS::WAITING_AUTHORISATION ? "auth" :
				                             m_status == STATUS::WAITING_LOGIN        ? "login" : "config");
				close(false);
				open();
				return;
			}
		} else if (::memcmp(m_buffer, "RPTACK",  6U) == 0) {
			switch (m_status) {
				case STATUS::WAITING_LOGIN:
					LogDebug("%s, Sending authorisation", m_name.c_str());
					::memcpy(m_salt, m_buffer + 6U, sizeof(uint32_t));
					writeAuthorisation();
					m_status = STATUS::WAITING_AUTHORISATION;
					m_timeoutTimer.start();
					m_retryTimer.start();
					break;
				case STATUS::WAITING_AUTHORISATION:
					LogDebug("%s, Sending configuration", m_name.c_str());
					writeConfig();
					m_status = STATUS::WAITING_CONFIG;
					m_timeoutTimer.start();
					m_retryTimer.start();
					break;
				case STATUS::WAITING_CONFIG:
					if (m_options.empty()) {
						LogMessage("%s, Logged into the master successfully", m_name.c_str());
						WriteJSONStatus("Logged into DMR Network: " + m_name);
						m_status = STATUS::RUNNING;
					} else {
						LogDebug("%s, Sending options", m_name.c_str());
						writeOptions();
						m_status = STATUS::WAITING_OPTIONS;
					}
					m_timeoutTimer.start();
					m_retryTimer.start();
					break;
				case STATUS::WAITING_OPTIONS:
					LogMessage("%s, Logged into the master successfully", m_name.c_str());
					WriteJSONStatus("Logged into DMR Network: " + m_name);
					m_status = STATUS::RUNNING;
					m_timeoutTimer.start();
					m_retryTimer.start();
					break;
				default:
					break;
			}
		} else if (::memcmp(m_buffer, "MSTCL",   5U) == 0) {
			LogError("%s, Master is closing down", m_name.c_str());
			WriteJSONStatus("Connection closing into DMR Network: " + m_name);
			writeJSONLinkFailed(m_name, "closed");
			close(false);
			open();
		} else if (::memcmp(m_buffer, "MSTPONG", 7U) == 0) {
			m_timeoutTimer.start();
		} else if (::memcmp(m_buffer, "RPTSBKN", 7U) == 0) {
			m_beacon = true;
		} else if ((::memcmp(m_buffer, "DTCNAK",  6U) == 0) && m_trunkingEnabled) {
			if (m_status == STATUS::RUNNING) {
				LogWarning("%s, Login to the master via DTC protocol has failed, retrying login ...", m_name.c_str());
				m_status = STATUS::WAITING_LOGIN;
				m_timeoutTimer.start();
				m_retryTimer.start();
			} else {
				/* Once the modem death spiral has been prevented in Modem.cpp
				   the Network sometimes times out and reaches here.
				   We want it to reconnect so... */
				LogError("%s, Login to the master via DTC protocol has failed, retrying network ...", m_name.c_str());
				close(false);
				open();
				return;
			}
		} else if ((::memcmp(m_buffer, "DTCACK",  6U) == 0) && m_trunkingEnabled) {
			switch (m_status) {
				case STATUS::WAITING_LOGIN:
					LogDebug("%s, Sending DTC authorisation", m_name.c_str());
					::memcpy(m_salt, m_buffer + 6U, sizeof(uint32_t));
					writeAuthorisation();
					m_status = STATUS::WAITING_AUTHORISATION;
					m_timeoutTimer.start();
					m_retryTimer.start();
					break;

				case STATUS::WAITING_AUTHORISATION:
					LogDebug("%s, Sending DTC configuration", m_name.c_str());
					writeConfig();
					m_status = STATUS::WAITING_CONFIG;
					m_timeoutTimer.start();
					m_retryTimer.start();
					break;

				case STATUS::WAITING_CONFIG: {
					if (m_options.empty()) {
						LogMessage("%s, Logged into the master via DTC protocol successfully", m_name.c_str());
						m_status = STATUS::RUNNING;
						const unsigned char len = 5U;
						unsigned char msg_buffer[len];
						msg_buffer[0U] = 'D';
						msg_buffer[1U] = 'M';
						msg_buffer[2U] = 'R';
						msg_buffer[3U] = 'T';
						msg_buffer[4U] = 0xC1;
						m_rxData.addData(&len, 1U);
						m_rxData.addData(msg_buffer, len);
					} else {
						LogDebug("%s, Sending DTC options", m_name.c_str());
						writeOptions();
						m_status = STATUS::WAITING_OPTIONS;
					}
					m_timeoutTimer.start();
					m_retryTimer.start();
					break;
				}

				case STATUS::WAITING_OPTIONS: {
					LogMessage("%s, Logged into the master via DTC protocol successfully", m_name.c_str());
					m_status = STATUS::RUNNING;
					const unsigned char len = 5U;
					unsigned char msg_buffer[len];
					msg_buffer[0U] = 'D';
					msg_buffer[1U] = 'M';
					msg_buffer[2U] = 'R';
					msg_buffer[3U] = 'T';
					msg_buffer[4U] = 0xC1;
					m_rxData.addData(&len, 1U);
					m_rxData.addData(msg_buffer, len);
					m_timeoutTimer.start();
					m_retryTimer.start();
					break;
				}

				default:
					break;
			}
		} else if ((::memcmp(m_buffer, "DTCCL",   5U) == 0) && m_trunkingEnabled) {
			LogError("%s, Master is closing down", m_name.c_str());
			const unsigned char len = 5U;
			unsigned char msg_buffer[len];
			msg_buffer[0U] = 'D';
			msg_buffer[1U] = 'M';
			msg_buffer[2U] = 'R';
			msg_buffer[3U] = 'T';
			msg_buffer[4U] = 0xC2;
			m_rxData.addData(&len, 1U);
			m_rxData.addData(msg_buffer, len);
			close(false);
			open();
		} else if ((::memcmp(m_buffer, "DTCPONG", 7U) == 0) && m_trunkingEnabled) {
			m_timeoutTimer.start();
		} else if ((::memcmp(m_buffer, "DTCSBKN", 7U) == 0) && m_trunkingEnabled) {
			m_beacon = true;
		} else {
			char buffer[100U];
			::sprintf(buffer, "%s, Unknown packet from the master", m_name.c_str());
			CUtils::dump(buffer, m_buffer, length);
		}
	}

	m_retryTimer.clock(ms);
	if (m_retryTimer.isRunning() && m_retryTimer.hasExpired()) {
		switch (m_status) {
			case STATUS::WAITING_LOGIN:
				writeLogin();
				break;
			case STATUS::WAITING_AUTHORISATION:
				writeAuthorisation();
				break;
			case STATUS::WAITING_OPTIONS:
				writeOptions();
				break;
			case STATUS::WAITING_CONFIG:
				writeConfig();
				break;
			case STATUS::RUNNING:
				writePing();
				break;
			default:
				break;
		}

		m_retryTimer.start();
	}

	m_timeoutTimer.clock(ms);
	if (m_timeoutTimer.isRunning() && m_timeoutTimer.hasExpired()) {
		LogError("%s, Connection to the master has timed out, retrying connection", m_name.c_str());
		WriteJSONStatus("Failed connection into DMR Network: " + m_name);
		writeJSONLinkFailed(m_name, "timeout");
		close(false);
		open();
	}
}

bool CDMRNetwork::writeLogin()
{
	unsigned char buffer[8U];

	if (m_trunkingEnabled)
		::memcpy(buffer + 0U, "DTCL", 4U);
	else
		::memcpy(buffer + 0U, "RPTL", 4U);

	::memcpy(buffer + 4U, m_id, 4U);

	return write(buffer, 8U);
}

bool CDMRNetwork::writeAuthorisation()
{
	size_t size = m_password.size();

	unsigned char* in = new unsigned char[size + sizeof(uint32_t)];
	::memcpy(in, m_salt, sizeof(uint32_t));
	for (size_t i = 0U; i < size; i++)
		in[i + sizeof(uint32_t)] = m_password.at(i);

	unsigned char out[40U];

	if (m_trunkingEnabled)
		::memcpy(out + 0U, "DTCK", 4U);
	else
		::memcpy(out + 0U, "RPTK", 4U);

	::memcpy(out + 4U, m_id, 4U);

	CSHA256 sha256;
	sha256.buffer(in, (unsigned int)(size + sizeof(uint32_t)), out + 8U);

	delete[] in;

	return write(out, 40U);
}

bool CDMRNetwork::writeOptions()
{
	char buffer[300U];

	if (m_trunkingEnabled)
		::memcpy(buffer + 0U, "DTCO", 4U);
	else
		::memcpy(buffer + 0U, "RPTO", 4U);

	::memcpy(buffer + 4U, m_id, 4U);
	::strcpy(buffer + 8U, m_options.c_str());

	return write((unsigned char*)buffer, (unsigned int)m_options.length() + 8U);
}

bool CDMRNetwork::writeConfig()
{
	char buffer[400U];

	if (m_trunkingEnabled)
		::memcpy(buffer + 0U, "DTCC", 4U);
	else
		::memcpy(buffer + 0U, "RPTC", 4U);

	::memcpy(buffer + 4U, m_id, 4U);
	::memcpy(buffer + 8U, m_configData, m_configLen);

	if (!m_location)
		::memcpy(buffer + 38U, "0.00000000.000000", 17U);

	return write((unsigned char*)buffer, m_configLen + 8U);
}

bool CDMRNetwork::writePing()
{
	unsigned char buffer[11U];

	if (m_trunkingEnabled)
		::memcpy(buffer + 0U, "DTCPING", 7U);
	else
		::memcpy(buffer + 0U, "RPTPING", 7U);

	::memcpy(buffer + 7U, m_id, 4U);

	return write(buffer, 11U);
}

bool CDMRNetwork::wantsBeacon()
{
	bool beacon = m_beacon;

	m_beacon = false;

	return beacon;
}

bool CDMRNetwork::write(const unsigned char* data, unsigned int length)
{
	assert(data != nullptr);
	assert(length > 0U);

	if (m_debug)
		CUtils::dump(1U, "Network Transmitted", data, length);

	bool ret = m_socket.write(data, length, m_addr, m_addrLen);
	if (!ret) {
		LogError("%s, Socket has failed when writing data to the master, retrying connection", m_name.c_str());
		writeJSONLinkFailed(m_name, "socket");
		close(false);
		open();
		return false;
	}

	return true;
}
