set(VCPKG_TARGET_ARCHITECTURE x64)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE dynamic)
set(VCPKG_PROVIDED_FORTRAN ON)

# Keep vcpkg ports on MSVC 2022 v143 (matching CMake under a VS 2022 developer prompt and the frozen manifest);
# vcpkg's standalone compiler detection otherwise picks the newest installed VS (e.g. VS 18 / v145).
if(DEFINED ENV{VCPKG_PLATFORM_TOOLSET} AND NOT "$ENV{VCPKG_PLATFORM_TOOLSET}" STREQUAL "")
    set(VCPKG_PLATFORM_TOOLSET "$ENV{VCPKG_PLATFORM_TOOLSET}")
else()
    set(VCPKG_PLATFORM_TOOLSET "v143")
endif()
