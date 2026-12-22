cmake_minimum_required(VERSION 3.16)

project(obs-cancel-recording VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)

find_package(libobs REQUIRED)
find_package(obs-frontend-api REQUIRED)
find_package(Qt6 REQUIRED COMPONENTS Widgets)

add_library(cancel-recording MODULE src/cancel-recording.cpp)

target_link_libraries(cancel-recording
	PRIVATE
		OBS::libobs
		OBS::obs-frontend-api
		Qt6::Widgets
)

set_target_properties(cancel-recording PROPERTIES
	PREFIX ""
)

if(UNIX AND NOT APPLE)
	include(GNUInstallDirs)
	set(OBS_PLUGIN_DESTINATION
		"${CMAKE_INSTALL_LIBDIR}/obs-plugins"
		CACHE STRING "Destination for OBS plugin module"
	)
	install(TARGETS cancel-recording LIBRARY DESTINATION "${OBS_PLUGIN_DESTINATION}")
endif()
