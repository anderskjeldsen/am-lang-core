# FocosHello

A small AmLang program for focOS: collections, doubles, a file in `RAM:` and
two threads. It is built with am-cc and am-ld from the Compiler V2 toolchain,
which has the focOS SDK:

```sh
source <the toolchain folder>/env.sh
amlc build . -bt focos-m68k
```

The program is `builds-v2/bin/focos-m68k/app` (with Compiler V1,
`builds/focos-m68k/bin/app`). Copy it to a disk and run it from the shell. It
leaves `RAM:amlang.txt` behind.

A program has a stack of 1 MB; `-DAM_FOCOS_STACK=<bytes>` in
`gccAdditionalOptions` changes it. A thread has 512 KB unless it sets
`stackSize`. focOS does not check stacks, so a program that uses more
overwrites memory: it stops, or fails somewhere else.
