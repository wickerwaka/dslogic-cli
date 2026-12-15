##
## dslogic-cli: headless capture for DreamSourceLab DSLogic devices.
##
## Derived from DSView:
## Copyright (C) 2012 Joel Holdsworth <joel@airwebreathe.org.uk>
## Copyright (C) 2012-2013 Alexandru Gagniuc <mr.nuke.me@gmail.com>
## Copyright (C) 2013-2022 DreamSourceLab <support@dreamsourcelab.com>
##
## This program is free software: you can redistribute it and/or modify
## it under the terms of the GNU General Public License as published by
## the Free Software Foundation, either version 2 of the License, or
## (at your option) any later version.
##
## This program is distributed in the hope that it will be useful,
## but WITHOUT ANY WARRANTY; without even the implied warranty of
## MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
## GNU General Public License for more details.
##
## You should have received a copy of the GNU General Public License
## along with this program.  If not, see <http://www.gnu.org/licenses/>.
##

cmake_minimum_required(VERSION 3.10)

project(dslogic-cli VERSION 0.1.0 LANGUAGES C)

include(GNUInstallDirs)
list(APPEND CMAKE_MODULE_PATH "${CMAKE_SOURCE_DIR}/CMake")

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
	set(CMAKE_BUILD_TYPE Release CACHE STRING
		"Choose the type of build: Debug Release RelWithDebInfo MinSizeRel." FORCE)
endif()

if(CMAKE_SYSTEM_NAME MATCHES "Linux")
	set(_udev_default ON)
else()
	set(_udev_default OFF)
endif()
option(INSTALL_UDEV_RULES "Install the DreamSourceLab udev rules (Linux)" ${_udev_default})

# Resource data (firmware/bitstreams in res/, demo samples in demo/) is
# installed here and located at runtime by dslogic-cli.
set(DSLOGIC_CLI_DATA_DIR "${CMAKE_INSTALL_FULL_DATADIR}/dslogic-cli")

#===============================================================================
#= Dependencies
#-------------------------------------------------------------------------------

find_package(PkgConfig REQUIRED)
pkg_search_module(GLIB REQUIRED glib-2.0)

find_package(libusb-1.0)
if(NOT LIBUSB_1_FOUND)
	message(FATAL_ERROR "Please install libusb-1.0!")
endif()

find_package(ZLIB REQUIRED)
find_package(Threads REQUIRED)

#===============================================================================
#= Sources
#-------------------------------------------------------------------------------

set(libsigrok4DSL_SOURCES
	libsigrok4DSL/version.c
	libsigrok4DSL/strutil.c
	libsigrok4DSL/std.c
	libsigrok4DSL/session_driver.c
	libsigrok4DSL/session.c
	libsigrok4DSL/log.c
	libsigrok4DSL/hwdriver.c
	libsigrok4DSL/error.c
	libsigrok4DSL/backend.c
	libsigrok4DSL/output/output.c
	libsigrok4DSL/input/input.c
	libsigrok4DSL/hardware/demo/demo.c
	libsigrok4DSL/input/in_binary.c
	libsigrok4DSL/input/in_vcd.c
	libsigrok4DSL/input/in_wav.c
	libsigrok4DSL/output/csv.c
	libsigrok4DSL/output/gnuplot.c
	libsigrok4DSL/output/srzip.c
	libsigrok4DSL/output/vcd.c
	libsigrok4DSL/hardware/DSL/dslogic.c
	libsigrok4DSL/hardware/common/usb.c
	libsigrok4DSL/hardware/common/ezusb.c
	libsigrok4DSL/trigger.c
	libsigrok4DSL/dsdevice.c
	libsigrok4DSL/hardware/DSL/dscope.c
	libsigrok4DSL/hardware/DSL/command.c
	libsigrok4DSL/hardware/DSL/dsl.c
	libsigrok4DSL/lib_main.c
)

set(common_SOURCES
	common/minizip/zip.c
	common/minizip/unzip.c
	common/minizip/ioapi.c
	common/log/xlog.c
)

set(cli_SOURCES
	cli/dslogic-cli.c
	cli/output_csv.c
	cli/output_vcd.c
	cli/trigger_parse.c
	cli/capture_mode.c
)

#===============================================================================
#= dslogic-cli
#-------------------------------------------------------------------------------

add_executable(dslogic-cli
	${cli_SOURCES}
	${libsigrok4DSL_SOURCES}
	${common_SOURCES}
)

# The vendored libsigrok4DSL code predates modern compilers; GNU C11 with these
# diagnostics relaxed lets it build on current GCC/Clang.
set_target_properties(dslogic-cli PROPERTIES
	C_STANDARD 11
	C_EXTENSIONS ON
	RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
)
target_compile_options(dslogic-cli PRIVATE
	-Wall
	-Wno-implicit-function-declaration
	-Wno-int-conversion
	-Wno-unused-parameter
	-Wno-sign-compare
)

target_include_directories(dslogic-cli PRIVATE
	${CMAKE_SOURCE_DIR}/libsigrok4DSL
	${CMAKE_SOURCE_DIR}/common
	${GLIB_INCLUDE_DIRS}
	${LIBUSB_1_INCLUDE_DIRS}
	${ZLIB_INCLUDE_DIRS}
)

target_compile_definitions(dslogic-cli PRIVATE
	# Expose POSIX/GNU declarations (strdup, strtok_r, ...).
	_GNU_SOURCE
	DSLOGIC_CLI_SOURCE_RES="${CMAKE_SOURCE_DIR}"
	DSLOGIC_CLI_INSTALL_RES="${DSLOGIC_CLI_DATA_DIR}"
	DSLOGIC_CLI_VERSION="${PROJECT_VERSION}"
)

target_link_directories(dslogic-cli PRIVATE ${GLIB_LIBRARY_DIRS})
target_link_libraries(dslogic-cli PRIVATE
	${GLIB_LIBRARIES}
	${LIBUSB_1_LIBRARIES}
	ZLIB::ZLIB
	Threads::Threads
	m
)

#===============================================================================
#= Installation
#-------------------------------------------------------------------------------

install(TARGETS dslogic-cli DESTINATION ${CMAKE_INSTALL_BINDIR})
install(DIRECTORY res demo DESTINATION ${CMAKE_INSTALL_DATADIR}/dslogic-cli)

if(INSTALL_UDEV_RULES)
	if(IS_DIRECTORY /usr/lib/udev/rules.d)
		set(_udev_dir /usr/lib/udev/rules.d)
	elseif(IS_DIRECTORY /lib/udev/rules.d)
		set(_udev_dir /lib/udev/rules.d)
	else()
		set(_udev_dir /etc/udev/rules.d)
	endif()
	set(UDEV_RULES_DIR ${_udev_dir} CACHE PATH "Where to install udev rules")
	install(FILES DreamSourceLab.rules DESTINATION ${UDEV_RULES_DIR}
		RENAME 60-dreamsourcelab.rules)
endif()
