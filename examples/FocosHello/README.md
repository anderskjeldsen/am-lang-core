# FocosHello

A small AmLang program for focOS (`../../../amiga-inspired-os`): collections,
doubles, a file in `RAM:` and two threads.

    java -jar ../../../amlc.jar build . -bt focos-m68k

The build runs in the `focos-m68k-builder:trixie` Docker image
(`docker build -t focos-m68k-builder:trixie ../../tools/focos`) and leaves a
focOS module in `builds/focos-m68k/bin/app`. Strip it before copying it to a
disk (`m68k-linux-gnu-strip --strip-unneeded`), then run it from the shell.

The program asks focOS for a 64 KiB stack (`AM_FOCOS_STACK`, set with `-D`
in `gccAdditionalOptions`), and its threads get the same unless they set
`stackSize`. The focOS default is 8 KiB, and no Shell setting changes it.

For QEMU raspi4b, build the Docker image on an ARM64 host and use the
ARM64 target. Run these commands from this example's directory.

```sh
docker build --platform linux/arm64 -t focos-arm64-builder:trixie -f ../../tools/focos/Dockerfile.arm64 ../../tools/focos
java -jar ~/Projects/AmLang/amlc.jar build . -bt focos-arm64 -lpp ../../..
```

Copy `builds/focos-arm64/bin/app` to a writable FAT volume and launch it
from the Pi shell. Use an SDK with the program allocation imports and
dos.library v6 for both targets. The example leaves `RAM:amlang.txt` behind.
