# 32-bit x86 build on a 64-bit Linux host (multilib compiler + 32-bit libusb).
#   Debian/Ubuntu: dpkg --add-architecture i386 && apt-get update
#                  apt-get install g++-multilib libusb-1.0-0-dev:i386
#   Gentoo:        ABI_X86="64 32" for dev-libs/libusb and its dependencies
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR i686)
set(CMAKE_CXX_FLAGS_INIT -m32)

# Look for the 32-bit .pc files only: Debian layout, then Gentoo/Fedora layout.
set(ENV{PKG_CONFIG_LIBDIR}
    "/usr/lib/i386-linux-gnu/pkgconfig:/usr/lib/pkgconfig:/usr/lib32/pkgconfig:/usr/share/pkgconfig")
