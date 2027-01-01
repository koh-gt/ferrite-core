UNIX BUILD NOTES
====================
Some notes on how to build Ferrite Core in Unix.

(For BSD specific instructions, see `build-*bsd.md` in this directory.)

Note
---------------------
Always use absolute paths to configure and compile Ferrite Core and the dependencies.
For example, when specifying the path of the dependency:

	../dist/configure --enable-cxx --disable-shared --with-pic --prefix=$BDB_PREFIX

Here BDB_PREFIX must be an absolute path - it is defined using $(pwd) which ensures
the usage of the absolute path.

fmt: the distribution's `libfmt-dev` is enough, whatever its version (6.1.2 to 12 are known to work).
Ferrite Core uses fmt header-only, so no fmt library, static or shared, is linked.

To Build (64 bit x86 Ubuntu Linux)
---------------------
First install the packages listed under [Ubuntu & Debian](#ubuntu--debian) below. Then:

```bash
git clone https://github.com/koh-gt/ferrite-core.git
cd ferrite-core
./autogen.sh
./configure --with-incompatible-bdb --with-miniupnpc --enable-upnp-default --disable-tests --disable-shared --enable-static LDFLAGS="-static"
make -j$(nproc) # $(nproc) runs one compile job per CPU core
strip src/ferrite-cli src/ferrited src/ferrite-tx src/ferrite-wallet src/qt/ferrite-qt src/qt/ferrite-qt-fext
sudo make install # optional, installs into /usr/local
```

This will build ferrite-qt as well, if the dependencies are met.

These binaries use the build machine's shared libraries (Boost, libevent, and BerkeleyDB 5.3 with
`--with-incompatible-bdb`, among others), whatever `LDFLAGS="-static"` suggests, so they run only
where the same library versions are installed. With that BerkeleyDB, keep each wallet in a directory of
its own (see [Berkeley DB](#berkeley-db)). For binaries to distribute, build the dependencies
with [depends](/depends/README.md), as for Windows. depends downloads the sources with `curl` and
runs `python3`, both in the build requirements below; the library packages below are for building without depends:

```bash
make -C depends HOST=x86_64-pc-linux-gnu -j$(nproc)
./autogen.sh
CONFIG_SITE=$PWD/depends/x86_64-pc-linux-gnu/share/config.site ./configure --prefix=/ LDFLAGS="-static-libstdc++"
make -j$(nproc)
```

`ferrited`, `ferrite-cli`, `ferrite-tx` and `ferrite-wallet` link only glibc and libgcc dynamically.
`ferrite-qt` also loads the system's fontconfig, FreeType and libxcb (`libfontconfig.so.1`,
`libfreetype.so.6` and `libxcb.so.1`, from the packages `libfontconfig1`, `libfreetype6` and `libxcb1`
on Debian and Ubuntu), and it needs `xkb-data` for keyboard input; desktop installs have all four.
The binaries need a glibc at least as new as the newest symbol version they use, which depends on the
build machine: built on Ubuntu 22.04 (glibc 2.35), glibc 2.34 or later. To see it:

    objdump -T src/ferrited | grep -o 'GLIBC_[0-9.]*' | sort -uV | tail -1

`make -C src check-security` checks that the binaries are hardened. `make -C src check-symbols`
checks Linux binaries only when configure was given `--enable-glibc-back-compat`; otherwise it prints nothing.

UPnP: this build includes UPnP support but leaves it off unless `-upnp=1` is set. The Windows
instructions pass `--enable-upnp-default`, which turns it on by default in the Windows binaries.

Known Issues:
```
src/qt/bitcoin.cpp:461: undefined reference to `qInitResources_bitcoin()'
collect2: error: ld returned 1 exit status

touch src/qt/bitcoin.qrc
```

Dependencies
---------------------

These dependencies are required:

 Library     | Purpose          | Description
 ------------|------------------|----------------------
 libboost    | Utility          | Library for threading, data structures, etc
 libevent    | Networking       | OS independent asynchronous networking
 fmt         | Formatting       | String formatting in the MWEB code, used header-only (only the headers are needed)

Optional dependencies:

 Library     | Purpose          | Description
 ------------|------------------|----------------------
 miniupnpc   | UPnP Support     | Firewall-jumping support
 libdb4.8    | Berkeley DB      | Wallet storage (only needed when wallet enabled)
 qt          | GUI              | GUI toolkit (only needed when GUI enabled)
 libqrencode | QR codes in GUI  | Optional for generating QR codes (only needed when GUI enabled)
 univalue    | Utility          | JSON parsing and encoding (bundled version will be used unless --with-system-univalue passed to configure)
 libzmq3     | ZMQ notification | Optional, allows generating ZMQ notifications (requires ZMQ version >= 4.0.0)
 sqlite3     | SQLite DB        | Optional, wallet storage (only needed when wallet enabled)

For the versions used, see [dependencies.md](dependencies.md)

Memory Requirements
--------------------

C++ compilers are memory-hungry. It is recommended to have at least 1.5 GB of
memory available when compiling Ferrite Core. On systems with less, gcc can be
tuned to conserve memory with additional CXXFLAGS:


    ./configure CXXFLAGS="--param ggc-min-expand=1 --param ggc-min-heapsize=32768"

Alternatively, or in addition, debugging information can be skipped for compilation. The default compile flags are
`-g -O2`, and can be changed with:

    ./configure CXXFLAGS="-O2"

Finally, clang (often less resource hungry) can be used instead of gcc, which is used by default:

    ./configure CXX=clang++ CC=clang

## Linux Distribution Specific Instructions

### Ubuntu & Debian

#### Dependency Build Instructions

Build requirements:

    sudo apt-get install build-essential libtool autotools-dev automake pkg-config bsdmainutils python3 curl git

Now, you can either build from self-compiled [depends](/depends/README.md) or install the required dependencies:

    sudo apt-get install libevent-dev libboost-system-dev libboost-filesystem-dev libboost-test-dev libboost-thread-dev libfmt-dev

BerkeleyDB 4.8 is required for the wallet. Build it with the script in contrib/, from the root
of the repository. It checks the download's SHA-256 hash and applies the patch that renames
BerkeleyDB's `__atomic_compare_exchange`, which recent GCC versions reject:

```
./contrib/install_db4.sh `pwd`
```

Then pass the `BDB_LIBS` and `BDB_CFLAGS` that it prints to `./configure`.

Ubuntu and Debian have their own `libdb-dev` and `libdb++-dev` packages, but these will install
BerkeleyDB 5.1 or later. This will break binary wallet compatibility with the distributed executables, which
are based on BerkeleyDB 4.8. If you do not care about wallet compatibility,
pass `--with-incompatible-bdb` to configure.

Otherwise, you can build from self-compiled `depends` (see above).

SQLite is required for the wallet:

    sudo apt install libsqlite3-dev

To build Ferrite Core without wallet, see [*Disable-wallet mode*](/doc/build-unix.md#disable-wallet-mode)


Optional (see `--with-miniupnpc` and `--enable-upnp-default`):

    sudo apt-get install libminiupnpc-dev

ZMQ dependencies (provides ZMQ API):

    sudo apt-get install libzmq3-dev

GUI dependencies:

If you want to build ferrite-qt, make sure that the required packages for Qt development
are installed. Qt 5 is necessary to build the GUI.
To build without GUI pass `--without-gui`.

To build with Qt 5 you need the following:

    sudo apt-get install libqt5gui5 libqt5core5a libqt5dbus5 qttools5-dev qttools5-dev-tools

libqrencode (optional) can be installed with:

    sudo apt-get install libqrencode-dev

Once these are installed, they will be found by configure and a ferrite-qt executable will be
built by default.


### Fedora

#### Dependency Build Instructions

Build requirements:

    sudo dnf install gcc-c++ libtool make autoconf automake libevent-devel boost-devel libdb4-devel libdb4-cxx-devel python3 fmt-devel

Optional (see `--with-miniupnpc` and `--enable-upnp-default`):

    sudo dnf install miniupnpc-devel

ZMQ dependencies (provides ZMQ API):

    sudo dnf install zeromq-devel

To build with Qt 5 you need the following:

    sudo dnf install qt5-qttools-devel qt5-qtbase-devel

libqrencode (optional) can be installed with:

    sudo dnf install qrencode-devel

SQLite can be installed with:

    sudo dnf install sqlite-devel

Notes
-----
The release is built with GCC and then "strip ferrited" to strip the symbols. The depends builds
are compiled with `-O2` and no `-g`, so this makes them only about 15-20% smaller (v3.3.0 on
Ubuntu 22.04: ferrited 16.9 MB to 13.9 MB, ferrite-qt 42.4 MB to 36.2 MB).


miniupnpc
---------

[miniupnpc](https://miniupnp.tuxfamily.org) may be used for UPnP port mapping.  It can be downloaded from [here](
https://miniupnp.tuxfamily.org/files/).  UPnP support is compiled in and
turned off by default.  See the configure options for upnp behavior desired:

	--without-miniupnpc      No UPnP support miniupnp not required
	--disable-upnp-default   (the default) UPnP support turned off by default at runtime
	--enable-upnp-default    UPnP support turned on by default at runtime


Berkeley DB
-----------
It is recommended to use Berkeley DB 4.8. If you have to build it yourself,
you can use [the installation script included in contrib/](/contrib/install_db4.sh)
like so:

```shell
./contrib/install_db4.sh `pwd`
```

from the root of the repository.

The script and `depends` build the library with the option `--enable-umrw`, with which it clears a page of a file before
it uses it. Without this option, a wallet file can hold data of another wallet file from the same directory, in parts
that are not in use. With a library that is built without it, keep each wallet in a directory of its own, as
`createwallet` does. They also apply a patch without which a wallet can be impossible to load if a write to the disk
failed and the program then ended without a normal stop.

**Note**: You only need Berkeley DB if the wallet is enabled (see [*Disable-wallet mode*](/doc/build-unix.md#disable-wallet-mode)).

Boost
-----
If you need to build Boost yourself:

	sudo su
	./bootstrap.sh
	./bjam install


Security
--------
To help make your Ferrite Core installation more secure by making certain attacks impossible to
exploit even if a vulnerability is found, binaries are hardened by default.
This can be disabled with:

Hardening Flags:

	./configure --enable-hardening
	./configure --disable-hardening


Hardening enables the following features:
* _Position Independent Executable_: Build position independent code to take advantage of Address Space Layout Randomization
    offered by some kernels. Attackers who can cause execution of code at an arbitrary memory
    location are thwarted if they don't know where anything useful is located.
    The stack and heap are randomly located by default, but this allows the code section to be
    randomly located as well.

    On an AMD64 processor where a library was not compiled with -fPIC, this will cause an error
    such as: "relocation R_X86_64_32 against `......' can not be used when making a shared object;"

    To test that you have built PIE executable, install scanelf, part of paxutils, and use:

    	scanelf -e ./ferrite

    The output should contain:

     TYPE
    ET_DYN

* _Non-executable Stack_: If the stack is executable then trivial stack-based buffer overflow exploits are possible if
    vulnerable buffers are found. By default, Ferrite Core should be built with a non-executable stack,
    but if one of the libraries it uses asks for an executable stack or someone makes a mistake
    and uses a compiler extension which requires an executable stack, it will silently build an
    executable without the non-executable stack protection.

    To verify that the stack is non-executable after compiling use:
    `scanelf -e ./ferrite`

    The output should contain:
	STK/REL/PTL
	RW- R-- RW-

    The STK RW- means that the stack is readable and writeable but not executable.

Disable-wallet mode
--------------------
When the intention is to run only a P2P node without a wallet, Ferrite Core may be compiled in
disable-wallet mode with:

    ./configure --disable-wallet

In this case there is no dependency on Berkeley DB 4.8 and SQLite.

Mining is also possible in disable-wallet mode using the `getblocktemplate` RPC call.

Additional Configure Flags
--------------------------
A list of additional configure flags can be displayed with:

    ./configure --help


Setup and Build Example: Arch Linux
-----------------------------------
This example lists the steps necessary to setup and build a command line only, non-wallet distribution of the latest changes on Arch Linux:

    pacman -S git base-devel boost libevent fmt python
    git clone https://github.com/koh-gt/ferrite-core.git
    cd ferrite-core/
    ./autogen.sh
    ./configure --disable-wallet --without-gui --without-miniupnpc
    make

`make` also builds the unit tests. Do not run them with `make check`: it runs every test case, including the ones
listed in `test/ferrite_unit_test_exclusions.txt`, which are known to fail on Ferrite Core and one of which needs more
than 11 GB of memory. CI skips the listed cases and runs all the others. To run the unit tests the same way, use these
commands in bash (see also [src/test/README.md](../src/test/README.md)):

    args=()
    while read -r t; do
      case "$t" in ''|'#'*) continue ;; esac
      args+=('--run_test=!'"$t")
    done < test/ferrite_unit_test_exclusions.txt
    src/test/test_ferrite --catch_system_errors=no --report_level=short "${args[@]}"

Note:
Enabling wallet support requires either compiling against a Berkeley DB newer than 4.8 (package `db`) using `--with-incompatible-bdb`,
or building and depending on a local version of Berkeley DB 4.8. The readily available Arch Linux packages are currently built using
`--with-incompatible-bdb` according to the [PKGBUILD](https://projects.archlinux.org/svntogit/community.git/tree/bitcoin/trunk/PKGBUILD).
As mentioned above, when maintaining portability of the wallet between the standard Ferrite Core distributions and independently built
node software is desired, Berkeley DB 4.8 must be used.


ARM Cross-compilation
-------------------
These steps can be performed on, for example, an Ubuntu VM. The depends system
will also work on other Linux distributions, however the commands for
installing the toolchain will be different.

Make sure you install the build requirements mentioned above.
Then, install the toolchain and curl:

    sudo apt-get install g++-arm-linux-gnueabihf curl

To build executables for ARM:

    cd depends
    make HOST=arm-linux-gnueabihf NO_QT=1
    cd ..
    ./autogen.sh
    ./configure --prefix=$PWD/depends/arm-linux-gnueabihf --enable-glibc-back-compat --enable-reduce-exports LDFLAGS=-static-libstdc++
    make


For further documentation on the depends system see [README.md](../depends/README.md) in the depends directory.
