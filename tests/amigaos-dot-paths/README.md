# AmigaOS "." and ".." path regression

`bash run.sh` builds this program for AmigaOS against `../../` with the
workspace `amlc.jar` and `amiga-gcc:13`, and runs it under the
`amiberry-headless` runner (override `AMLC_JAR`, `RUNNER`, `IMAGE`,
`RUN_TIMEOUT`). It checks that paths with "." and ".." parts work in the file,
stream and working-directory natives, that "/Volume/x" is "Volume:x", and that
the AmigaDOS forms ("//x", ":x", "Volume:x") keep their meaning. Success is the line
`AMIGAOS-DOT-PATHS PASSED`.
