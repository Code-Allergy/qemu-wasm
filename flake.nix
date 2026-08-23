{
  description = "QEMU WebAssembly fork with MTTCG and the rKernel browser bridge";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/0954f7ee2f6bb3dc7d4e3d0d8bcb8fd4bde4cfc5";
    keycodemapdb = {
      url = "git+https://gitlab.com/qemu-project/keycodemapdb.git?rev=f5772a62ec52591ff6870b7e8ef32482371f22c6&shallow=1";
      flake = false;
    };
  };

  outputs = {
    self,
    nixpkgs,
    keycodemapdb,
  }: let
    systems = ["x86_64-linux" "aarch64-linux"];
    forAllSystems = nixpkgs.lib.genAttrs systems;
  in {
    packages = forAllSystems (system: let
      pkgs = import nixpkgs {inherit system;};
      wasmCFlags = "-O3 -pthread -DWASM_BIGINT -m64 -msimd128";
      wasmLdFlags = "-pthread -sWASM_BIGINT=1 -sMEMORY64=2";
      emscriptenEnv = ''
        export HOME="$TMPDIR/home"
        export EM_CACHE="$TMPDIR/emscripten-cache"
        mkdir -p "$HOME" "$EM_CACHE"
        export CC=emcc
        export CXX=em++
        export AR=emar
        export RANLIB=emranlib
        export NM=emnm
        export CFLAGS="${wasmCFlags}"
        export CXXFLAGS="${wasmCFlags}"
        export LDFLAGS="${wasmLdFlags}"
      '';

      crossFile = pkgs.writeText "wasm64-emscripten.cross" ''
        [host_machine]
        system = 'emscripten'
        cpu_family = 'wasm64'
        cpu = 'wasm64'
        endian = 'little'

        [binaries]
        c = '${pkgs.emscripten}/bin/emcc'
        cpp = '${pkgs.emscripten}/bin/em++'
        ar = '${pkgs.emscripten}/bin/emar'
        ranlib = '${pkgs.emscripten}/bin/emranlib'
        strip = '${pkgs.emscripten}/bin/emstrip'
        pkg-config = '${pkgs.pkg-config}/bin/pkg-config'

        [properties]
        needs_exe_wrapper = true

        [built-in options]
        c_args = ['-O3', '-pthread', '-DWASM_BIGINT', '-m64', '-msimd128']
        cpp_args = ['-O3', '-pthread', '-DWASM_BIGINT', '-m64', '-msimd128']
        c_link_args = ['-pthread', '-sWASM_BIGINT=1', '-sMEMORY64=2', '-L${wasmResolv}/lib', '-lresolv']
        cpp_link_args = ['-pthread', '-sWASM_BIGINT=1', '-sMEMORY64=2', '-L${wasmResolv}/lib', '-lresolv']
      '';

      commonNativeInputs = with pkgs; [
        emscripten
        gnumake
        pkg-config
        python3
      ];
      qemuPython = pkgs.python3.withPackages (pythonPackages: with pythonPackages; [
        pip
        setuptools
        wheel
      ]);
      wasmResolv = pkgs.stdenvNoCC.mkDerivation {
        pname = "resolv-stub-wasm64";
        version = "1";
        dontUnpack = true;
        nativeBuildInputs = commonNativeInputs;
        dontStrip = true;
        buildPhase = ''
          runHook preBuild
          ${emscriptenEnv}
          cat > res_query.c <<'EOF'
          #include <netdb.h>
          int res_query(const char *name, int class, int type,
                        unsigned char *dest, int len)
          {
              h_errno = HOST_NOT_FOUND;
              return -1;
          }
          EOF
          emcc $CFLAGS -c res_query.c -o res_query.o
          emar rcs libresolv.a res_query.o
          runHook postBuild
        '';
        installPhase = ''
          runHook preInstall
          mkdir -p "$out/lib"
          cp libresolv.a "$out/lib/"
          runHook postInstall
        '';
      };

      wasmZlib = pkgs.stdenvNoCC.mkDerivation {
        pname = "zlib-wasm64";
        inherit (pkgs.zlib) version src;
        nativeBuildInputs = commonNativeInputs;
        dontStrip = true;
        configurePhase = ''
          runHook preConfigure
          ${emscriptenEnv}
          emconfigure ./configure --prefix="$out" --static
          runHook postConfigure
        '';
        buildPhase = ''
          runHook preBuild
          ${emscriptenEnv}
          emmake make -j"$NIX_BUILD_CORES"
          runHook postBuild
        '';
        installPhase = ''
          runHook preInstall
          ${emscriptenEnv}
          emmake make install
          runHook postInstall
        '';
      };

      wasmLibffi = pkgs.stdenvNoCC.mkDerivation {
        pname = "libffi-wasm64";
        inherit (pkgs.libffi) version src;
        nativeBuildInputs = commonNativeInputs ++ (with pkgs; [
          autoconf
          automake
          libtool
        ]);
        dontStrip = true;
        configurePhase = ''
          runHook preConfigure
          ${emscriptenEnv}
          if [ ! -x ./configure ]; then
            autoreconf -fiv
          fi
          emconfigure ./configure \
            --host=wasm64-unknown-linux \
            --prefix="$out" \
            --enable-static \
            --disable-shared \
            --disable-docs \
            --disable-multi-os-directory \
            --disable-raw-api
          runHook postConfigure
        '';
        buildPhase = ''
          runHook preBuild
          ${emscriptenEnv}
          emmake make -j"$NIX_BUILD_CORES"
          runHook postBuild
        '';
        installPhase = ''
          runHook preInstall
          ${emscriptenEnv}
          emmake make install
          runHook postInstall
        '';
      };

      wasmPcre2 = pkgs.stdenvNoCC.mkDerivation {
        pname = "pcre2-wasm64";
        inherit (pkgs.pcre2) version src;
        nativeBuildInputs = commonNativeInputs ++ (with pkgs; [
          autoconf
          automake
          libtool
        ]);
        dontStrip = true;
        configurePhase = ''
          runHook preConfigure
          ${emscriptenEnv}
          emconfigure ./configure \
            --host=wasm64-unknown-linux \
            --prefix="$out" \
            --enable-static \
            --disable-shared \
            --disable-jit \
            --disable-pcre2grep \
            --disable-pcre2test
          runHook postConfigure
        '';
        buildPhase = ''
          runHook preBuild
          ${emscriptenEnv}
          emmake make -j"$NIX_BUILD_CORES"
          runHook postBuild
        '';
        installPhase = ''
          runHook preInstall
          ${emscriptenEnv}
          emmake make install
          runHook postInstall
        '';
      };

      wasmPixman = pkgs.stdenvNoCC.mkDerivation {
        pname = "pixman-wasm64";
        inherit (pkgs.pixman) version src;
        nativeBuildInputs = commonNativeInputs ++ (with pkgs; [meson ninja]);
        dontStrip = true;
        configurePhase = ''
          runHook preConfigure
          ${emscriptenEnv}
          meson setup build \
            --prefix="$out" \
            --cross-file=${crossFile} \
            --default-library=static \
            --buildtype=release \
            -Dtests=disabled \
            -Ddemos=disabled
          runHook postConfigure
        '';
        buildPhase = ''
          runHook preBuild
          ${emscriptenEnv}
          meson compile -C build
          runHook postBuild
        '';
        installPhase = ''
          runHook preInstall
          ${emscriptenEnv}
          meson install -C build
          runHook postInstall
        '';
      };

      wasmGlib = pkgs.stdenvNoCC.mkDerivation {
        pname = "glib-wasm64";
        version = "2.84.0";
        src = pkgs.fetchurl {
          url = "https://download.gnome.org/sources/glib/2.84/glib-2.84.0.tar.xz";
          hash = "sha256-+II2AMuFQl4oFc+tguog/apThIKrdOcpPViz9kpa/2o=";
        };
        nativeBuildInputs = commonNativeInputs ++ (with pkgs; [
          bison
          flex
          gettext
          meson
          ninja
        ]);
        dontStrip = true;
        postPatch = ''
          patchShebangs tools
        '';
        configurePhase = ''
          runHook preConfigure
          ${emscriptenEnv}
          export PKG_CONFIG_PATH="${wasmZlib}/lib/pkgconfig:${wasmLibffi}/lib/pkgconfig:${wasmPcre2}/lib/pkgconfig"
          export CPATH="${wasmZlib}/include:${wasmLibffi}/include:${wasmPcre2}/include"
          meson setup build \
            --prefix="$out" \
            --cross-file=${crossFile} \
            --default-library=static \
            --buildtype=release \
            -Dselinux=disabled \
            -Dxattr=false \
            -Dlibmount=disabled \
            -Dnls=disabled \
            -Dtests=false \
            -Dglib_debug=disabled \
            -Dglib_assert=false \
            -Dglib_checks=false
          sed -i -E '/#define HAVE_POSIX_SPAWN 1/d' build/config.h
          sed -i -E '/#define HAVE_PTHREAD_GETNAME_NP 1/d' build/config.h
          runHook postConfigure
        '';
        buildPhase = ''
          runHook preBuild
          ${emscriptenEnv}
          export PKG_CONFIG_PATH="${wasmZlib}/lib/pkgconfig:${wasmLibffi}/lib/pkgconfig:${wasmPcre2}/lib/pkgconfig"
          meson compile -C build
          runHook postBuild
        '';
        installPhase = ''
          runHook preInstall
          ${emscriptenEnv}
          meson install -C build
          runHook postInstall
        '';
      };

      qemuWasm = pkgs.stdenvNoCC.mkDerivation {
        pname = "rkernel-qemu-wasm";
        version = "git";
        src = self;
        nativeBuildInputs = commonNativeInputs ++ (with pkgs; [
          bison
          flex
          meson
          ninja
          perl
          qemuPython
          stdenv.cc
          git
        ]);
        dontStrip = true;
        postPatch = ''
          patchShebangs configure scripts
          cp -R ${keycodemapdb} subprojects/keycodemapdb
          chmod -R u+w subprojects/keycodemapdb
        '';
        configurePhase = ''
          runHook preConfigure
          ${emscriptenEnv}
          export PKG_CONFIG_PATH="${wasmGlib}/lib/pkgconfig:${wasmPixman}/lib/pkgconfig:${wasmZlib}/lib/pkgconfig:${wasmLibffi}/lib/pkgconfig:${wasmPcre2}/lib/pkgconfig"
          export CPATH="${wasmGlib}/include/glib-2.0:${wasmGlib}/lib/glib-2.0/include:${wasmPixman}/include/pixman-1:${wasmZlib}/include:${wasmLibffi}/include:${wasmPcre2}/include"
          mkdir build
          cd build
          ../configure \
            --cpu=wasm64 \
            --enable-wasm64-32bit-address-limit \
            --cc=emcc \
            --cxx=em++ \
            --host-cc=${pkgs.stdenv.cc}/bin/cc \
            --python=${qemuPython}/bin/python3 \
            --cross-prefix= \
            --target-list=x86_64-softmmu \
            --enable-system \
            --disable-download \
            --disable-docs \
            --disable-guest-agent \
            --disable-tools \
            --disable-werror \
            --static
          runHook postConfigure
        '';
        buildPhase = ''
          runHook preBuild
          ${emscriptenEnv}
          export PKG_CONFIG_PATH="${wasmGlib}/lib/pkgconfig:${wasmPixman}/lib/pkgconfig:${wasmZlib}/lib/pkgconfig:${wasmLibffi}/lib/pkgconfig:${wasmPcre2}/lib/pkgconfig"
          cd "$NIX_BUILD_TOP/$sourceRoot/build"
          emmake make -j"$NIX_BUILD_CORES"
          runHook postBuild
        '';
        installPhase = ''
          runHook preInstall
          mkdir -p "$out/bin" "$out/firmware"
          cd "$NIX_BUILD_TOP/$sourceRoot/build"
          if [ -f qemu-system-x86_64.js ]; then
            # QEMU's composed Emscripten link currently emits its four-worker
            # default despite the later machine-file setting. QEMU creates
            # threads synchronously, so enforce the prewarmed pool in the
            # generated loader rather than allowing an asynchronous deadlock.
            substituteInPlace qemu-system-x86_64.js \
              --replace-fail 'pthreadPoolSize=4;' \
                             'pthreadPoolSize=16;'
            cp qemu-system-x86_64.js "$out/bin/qemu-system-x86_64.js"
          else
            cp qemu-system-x86_64 "$out/bin/qemu-system-x86_64.js"
          fi
          cp qemu-system-x86_64.wasm "$out/bin/"
          if [ -f qemu-system-x86_64.worker.js ]; then
            cp qemu-system-x86_64.worker.js "$out/bin/"
          fi
          cp ../pc-bios/bios-256k.bin ../pc-bios/kvmvapic.bin ../pc-bios/efi-virtio.rom \
            ../pc-bios/vgabios-virtio.bin "$out/firmware/"
          cp ../COPYING "$out/"
          printf '%s\n' '${self.rev or "dirty"}' > "$out/QEMU_REVISION"
          runHook postInstall
        '';
      };
    in {
      default = qemuWasm;
      qemu-wasm = qemuWasm;
      inherit wasmResolv wasmZlib wasmLibffi wasmPcre2 wasmPixman wasmGlib;
    });

    devShells = forAllSystems (system: let
      pkgs = import nixpkgs {inherit system;};
    in {
      default = pkgs.mkShell {
        packages = with pkgs; [
          emscripten
          meson
          ninja
          nodejs
          pkg-config
          python3
        ];
      };
    });
  };
}
