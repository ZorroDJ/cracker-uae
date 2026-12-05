# libipf - native IPF support library.
cmake_minimum_required(VERSION 3.16)

set(IPF_SOURCES
	"${CMAKE_CURRENT_SOURCE_DIR}/ipf.cpp"
	"${CMAKE_CURRENT_SOURCE_DIR}/own/ipf_own.cpp"
	"${CMAKE_CURRENT_SOURCE_DIR}/own/ipf_fdc.cpp"
)

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/caps/LibIPF/CapsLibAll.h")
	set(HAVE_CAPS_REFERENCE 1)
	target_compile_definitions(ipf PRIVATE HAVE_CAPS_REFERENCE=1)
	file(GLOB_RECURSE CAPS_SOURCES
		"${CMAKE_CURRENT_SOURCE_DIR}/caps/Codec/*.cpp"
		"${CMAKE_CURRENT_SOURCE_DIR}/caps/Core/*.cpp"
		"${CMAKE_CURRENT_SOURCE_DIR}/caps/CAPSImg/*.cpp"
		"${CMAKE_CURRENT_SOURCE_DIR}/caps/Compatibility/Posix/*.cpp"
	)
	list(APPEND IPF_SOURCES ${CAPS_SOURCES})
endif()

add_library(ipf STATIC ${IPF_SOURCES})

set_target_properties(ipf PROPERTIES
	POSITION_INDEPENDENT_CODE ON
	CXX_STANDARD 17
	CXX_STANDARD_REQUIRED YES
	CXX_EXTENSIONS NO
)

target_include_directories(ipf
	PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}"
	PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/own"
)

if(HAVE_CAPS_REFERENCE)
	target_include_directories(ipf PRIVATE
		"${CMAKE_CURRENT_SOURCE_DIR}/caps/Core"
		"${CMAKE_CURRENT_SOURCE_DIR}/caps/Compatibility/Posix"
		"${CMAKE_CURRENT_SOURCE_DIR}/caps/Compatibility/GCC4x"
		"${CMAKE_CURRENT_SOURCE_DIR}/caps/Codec"
		"${CMAKE_CURRENT_SOURCE_DIR}/caps/CAPSImg"
		"${CMAKE_CURRENT_SOURCE_DIR}/caps/Device"
		"${CMAKE_CURRENT_SOURCE_DIR}/caps/LibIPF"
	)
endif()

add_library(ipf::ipf ALIAS ipf)
