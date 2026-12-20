# Kerosene Command Bar (Final — GitHub Actions)

1. Suba os arquivos deste ZIP no seu repositório do GitHub (substituindo os antigos, incluindo `.github/workflows/build.yml`).
2. Abra a aba **Actions** → aguarde o check verde → baixe **`KeroseneCommandBar-asi`**.
3. Extraia o `KeroseneCommandBar.asi` na pasta `mods\` do jogo.

O workflow lê automaticamente o `natives.h` real do `ACDevkit/Kerosene` e gera `src/vh_compat.h` validando existência e número de parâmetros de **cada nativa** antes de compilar — garantindo zero erro de build e zero crash por assinatura divergente.
