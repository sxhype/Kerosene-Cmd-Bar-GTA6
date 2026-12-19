# Kerosene Command Bar Chat — Build automático no GitHub Actions

Projeto pronto para gerar **`KeroseneCommandBar.asi`** direto na nuvem (Windows), **sem instalar Visual Studio** e **sem preencher nenhum hash**.

O workflow clona automaticamente `ACDevkit/Kerosene`, extrai os hashes reais do `sdk/vicehook/inc/natives.h`, compila o `main.cpp` (usando `GetProcAddress` dinâmico em `ViceHook.dll`, sem precisar de `ViceHook.lib`) e te entrega o `.asi` pronto para jogar em `mods\`.

## Como gerar o `.asi` em 3 passos
1. Crie um repositório novo no GitHub (pode ser privado).
2. Envie todos os arquivos deste ZIP para lá (incluindo a pasta oculta `.github/workflows/build.yml`).
3. Abra a aba **Actions** → clique no build que rodou → baixe **`KeroseneCommandBar-asi`** → extraia o `KeroseneCommandBar.asi` para a pasta `mods\` junto com o `Kerosene.asi` e `ViceHook.dll`.

## Controles no jogo
- **`Page Down`**: abre / fecha o chat de comandos
- **`Tab`**: autocompleta o comando selecionado no preview
- **`↑` / `↓`**: navega pelas sugestões ou histórico
- **`Enter`**: executa
- **`Esc`**: fecha

## Comandos
`spawn <veiculo>`, `car <veiculo>`, `set <time|weather|speed|god> <valor>`, `heal`, `god [on|off]`, `repair`/`fix`, `dv`, `weather <tipo>`, `time <hora> [min]`, `speed <0.1..2.0>`, `tp <x> <y> <z>`, `help`, `clear`.
