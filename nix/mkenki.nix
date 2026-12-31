{
  lib,
  stdenv,
  src,
  sljit,
  mesaBridge,
  graphicsInputs,
  gnumake,
  curl,
  gmp,
  lmdb,
  openssl,
  libsodium,
  libblake3,
  secp256k1,
  libwebsockets,
  python3,
  criterion,
  pkg-config,
  compiler,
  cc,
  extraNativeBuildInputs ? [],
}: {
  pname,
  buildType,
  makeTarget ? "all",
  makeArgs ? "",
  installPackage ? true,
}:
stdenv.mkDerivation {
  inherit pname src;
  version = "0.1.0";
  NOGFX =
    if graphicsInputs == []
    then "0"
    else "1";
  # Inherited by overridden install/coverage phases and recursive Make calls.
  MESA_LIB = "${mesaBridge}/lib/libenki_mesa.a";

  nativeBuildInputs =
    [
      gnumake
      python3
      pkg-config
    ]
    ++ extraNativeBuildInputs;

  buildInputs =
    [
      curl
      gmp
      lmdb
      openssl
      libsodium
      libblake3
      secp256k1
      libwebsockets
      criterion
    ]
    ++ graphicsInputs;

  dontConfigure = true;
  strictDeps = true;
  enableParallelBuilding = true;
  hardeningDisable = ["fortify" "fortify3"];

  buildPhase = ''
    runHook preBuild
    make ${makeTarget} BUILD_TYPE=${buildType} CC=${compiler}/bin/${cc} SLJIT_DEFAULT_DIR=${sljit} ${makeArgs}
    runHook postBuild
  '';

  installPhase =
    if installPackage
    then ''
      runHook preInstall
      make install BUILD_TYPE=${buildType} PREFIX=$out SLJIT_DEFAULT_DIR=${sljit} ${makeArgs}
      runHook postInstall
    ''
    else ''
      runHook preInstall
      mkdir -p $out
      printf '%s\n' '${pname} passed' > $out/result.txt
      runHook postInstall
    '';

  meta = {
    description = "PLAN runtime and C libraries";
    homepage = "https://github.com/axsys-org/enki";
    license = lib.licenses.mit;
    mainProgram = "wisp";
    platforms = lib.platforms.unix;
  };
}
