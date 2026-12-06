/***************************************************************************
 * Ortin (IS-NITRO management) (ortin CLI)                                 *
 * main.cpp: Command line interface.                                       *
 *                                                                         *
 * Copyright (c) 2020 by David Korth.                                      *
 * SPDX-License-Identifier: GPL-2.0-or-later                               *
 ***************************************************************************/

#include "config.version.h"
#include "git.h"

// C includes.
#include <getopt.h>
#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>	// FIXME: usleep() for Windows

// C++ includes. (C namespace)
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstring>

#include <fstream>

// C++ includes.
#include <algorithm>
#include <locale>

// libusb
#include <libusb.h>

// IS-NITRO
#include "ISNitro.hpp"

// Commands
#include "loadable_cli_command.hpp"

#include "tcharx.h"
#ifdef _MSC_VER
# define ORTIN_CDECL __cdecl
#else
# define ORTIN_CDECL
#endif

std::string get_wanted_serial(int* argc, TCHAR *argv[]) {
	std::string wanted_serial = "";

	// Find --serial
	int found = -1;
	for(int i = 1; i < (*argc); i++) {
		std::string parsed_str = std::string(argv[i]);
		if(parsed_str == "--serial") {
			found = i;
			break;
		}
	}

	if((found == -1) || (found == ((*argc) - 1)))
		return wanted_serial;

	// Store the serial for later...
	wanted_serial = std::string(argv[found + 1]);

	// Remove --serial XXXXXXXX from the args for later
	for(int i = found + 2; i < (*argc); i++)
		argv[i-2] = argv[i];
	*argc -= 2;

	// Make it lowercase
	std::transform(wanted_serial.begin(), wanted_serial.end(), wanted_serial.begin(),
    [](unsigned char c){ return std::tolower(c); });

	return wanted_serial;
}

int ORTIN_CDECL _tmain(int argc, TCHAR *argv[])
{
	// Set the C and C++ locales.
	std::locale::global(std::locale(""));

	puts("Ortin Tool v" VERSION_STRING "\n"
		"Copyright (c) 2020 by David Korth.\n"
		"This program is NOT licensed or endorsed by Nintendo Co, Ltd."
	);
#ifdef RP_GIT_VERSION
	puts(RP_GIT_VERSION);
# ifdef RP_GIT_DESCRIBE
	puts(RP_GIT_DESCRIBE);
# endif
#endif
	putchar('\n');

	std::string wanted_serial = get_wanted_serial(&argc, argv);

	const loadable_cli_command_t* found_cli_cmd = get_cli_command_t_for_command(argc, argv);

	if(found_cli_cmd == NULL)
		return EXIT_FAILURE;

	if(!found_cli_cmd->requires_isne_connected)
		return found_cli_cmd->fn(NULL, argc, argv);

	int status = libusb_init(nullptr);
	if (status < 0) {
		fprintf(stderr, "*** ERROR: libusb_init() failed: %s\n", libusb_error_name(status));
		return EXIT_FAILURE;
	}

	const int do_all_num_placeholder = -100;
	int ret = 0;

	int num_to_do = 1;
	int num_done = 0;

	if(wanted_serial == "all") {
		num_to_do = do_all_num_placeholder;
		wanted_serial = "";
	}

	std::set<std::string> previously_opened = std::set<std::string>();

	while((num_to_do == do_all_num_placeholder) || (num_to_do > 0)) {
		ISNitro *nitro = new ISNitro(wanted_serial, &previously_opened);
		if ((!nitro) || (!nitro->isOpen())) {
			if((num_to_do == do_all_num_placeholder) && (num_done > 0)) {
				fprintf(stdout, "Cannot open any more units. Closing...\n");
				break;
			}
			fprintf(stderr, "*** ERROR: Unable to open the IS-NITRO unit.\n");
			libusb_exit(nullptr);
			return EXIT_FAILURE;
		}

		fprintf(stdout, "Opened IS Nitro Emulator '%s' with following command:\n", nitro->getCachedSerial().c_str());
		for(int i = 1; i < argc; i++)
			fprintf(stdout, "%s ", argv[i]);
		fprintf(stdout, "\n");

		// While it would be possible to open all of them at the beginning,
		// some drivers on the Windows side are finnicky with claiming USB
		// devices.
		// This is the only way to make sure the program does not
		// open the same device multiple times...
		previously_opened.insert(nitro->getCachedSerial());

		ret = found_cli_cmd->fn(nitro, argc, argv);

		delete nitro;

		if(ret < 0) {
			libusb_exit(nullptr);
			return ret;
		}

		if(num_to_do != do_all_num_placeholder)
			num_to_do -= 1;

		if(num_to_do != 0)
			fprintf(stdout, "\n");

		num_done += 1;
	}

	libusb_exit(nullptr);
	return ret;
}
