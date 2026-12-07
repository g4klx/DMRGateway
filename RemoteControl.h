/*
 *   Copyright (C) 2019,2021,2023,2025,2026 by Jonathan Naylor G4KLX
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

#ifndef	RemoteControl_H
#define	RemoteControl_H

#include <vector>
#include <string>

enum class REMOTE_COMMAND {
	ENABLE_NETWORK,
	ENABLE_XLX,
	DISABLE_NETWORK,
	DISABLE_XLX,
	LINK_XLX,
	UNLINK_XLX,
	CONNECTION_STATUS,
	CONFIG_HOSTS,
	NONE
};

class CDMRGateway;
class CDMRNetwork;

class CRemoteControl {
public:
	CRemoteControl(CDMRGateway* host);
	~CRemoteControl();

	REMOTE_COMMAND processCommand(const std::string& command);

	std::string getXLXNumber() const;
	char        getXLXModule() const;
	unsigned int getNetwork() const;

private:
	bool parseNetwork(const std::string& arg);

	CDMRGateway*             m_host;
	REMOTE_COMMAND           m_command;
	std::vector<std::string> m_args;
	std::string              m_xlxNumber;
	char                     m_xlxModule;
	unsigned int             m_network;
};

#endif
