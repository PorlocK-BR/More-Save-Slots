# More Save Slots — 1.1.3

Windows x64 · Title build 1.0.2.1 · VISE ABI 1.6 or newer with hook support

![More Save Slots – 120 manual save slots across 8 pages](media/More-Save-Slots.gif)

## English

Adds eight pages of 15 manual save slots to the game's existing save and load menus (120 slots in total, plus the shared autosave). Use Q/E on keyboard, LB/RB on Xbox or L1/R1 on PlayStation. The indicator follows the active input device and game language.

### Features

- Up to 480 manual save slots (32 configurable pages).
- Seamless page switching directly within the original save and load menus.
- Keyboard, Xbox and PlayStation controller support.
- Automatic input prompts and language detection.
- Support for 13 game languages.
- Existing saves are preserved on page 1.
- Shared autosave across all pages.
- No installer, scripts or administrator privileges required.
- Open-source under the MIT license.

Version 1.0.0 was tested with Vodka 0.7.7 through 0.9.0. Version 1.1.1 was tested with Vodka 0.9.0 (VISE 0.9.1 and 0.9.8) and Larp More Better 0.8.1 (VISE 0.9.8). Version 1.1.2 was tested with Vodka 0.9.2 (VISE 0.9.8). Version 1.1.3 was tested with Vodka Continued 1.1.6-beta.1 (Native and Legacy renderers, VISE 1.2.5). Other VISE-compatible projects may also work.

### Manual installation

1. Close the game and make a backup of your saves. Make sure the compatible VISE mod framework is installed.
2. Open the directory containing your Vodka or Larp More Better executable.
3. If upgrading from 1.0.0, remove `mods/MoreSaveSlots.dll` and `plugins/MoreSaveSlotsUI.asi` before installing 1.1.3. The old DLL is no longer used and can cause conflicts with the new single-file version.
4. Extract the `plugins` folder from the archive into that directory, so the file is at `plugins/MoreSaveSlots.asi`.
5. Start the game normally. Existing saves stay on their original pages. No conversion or migration is required.

The single ASI handles save slots and the interface through VISE. Future updates can simply replace `plugins/MoreSaveSlots.asi`. No installer, Python, PowerShell or administrator privileges are required. VISE is the only external mod dependency.

For Larp More Better, install the full VISE runtime beside the executable, including `xinput1_4.dll`, `vise_core.dll` and `profiles/`.

### Native and Legacy renderers

Use More Save Slots 1.1.3 or later with the Native renderer of Vodka Continued 1.1.4 or later. Vodka itself needs no changes. Version 1.1.3 was played on 1.1.6-beta.1. For 1.1.4 and 1.1.5, whose save code is the same, it passed automated tests against Vodka's own code. These Vodka versions do not start their Native renderer with More Save Slots 1.1.2, and Vodka's upcoming release replaces that version's save hooks, which would leave the extra pages unprotected.

The Legacy renderer and earlier Vodka versions (with VISE ABI 1.6 or newer) are still supported. There, 1.1.3 hooks the save functions the same way as 1.1.2. Version 1.1.3 was played on the Legacy renderer of 1.1.6-beta.1, but not on earlier Vodka versions.

Some script mods store their own data in your saves through VISE save records. With the Native renderer, that data is kept on every page. With Legacy and earlier versions, it is kept only on page 1 and in the shared autosave. The saves themselves work on every page.

### Settings and saves

In the active Vodka data directory (the folder containing `7952987A`), the mod creates `MoreSaveSlots.ini` on its first run. Set `Pages=8` under `[MoreSaveSlots]` to a value from 1 to 32, then restart. Reducing the count hides higher pages and keeps their saves. Vodka's 256 MiB save quota still applies to all pages together, and the log shows how much is used. `MoreSaveSlots.state` remembers the page and `MoreSaveSlots.log` contains diagnostics.

The normal save path is `<data>/7952987A/saves/<user>/<SCID>/`. Page one uses the original `SARC0000`–`SARC0014` containers. Later pages use `SPG2SARC0000`–`SPG2SARC0014`, `SPG3...`, etc., followed by the normal `~hash` suffix. `SARC0015` remains the common autosave. With the game closed, you can back up an individual save by copying its complete container directory, including versioned blobs and manifests. To restore to the same slot/page, use the original folder name and preserve a backup of any existing container before replacing it.

The mod detects the language configured by Vodka (`LARP_GAME_LANGUAGE`) or the Windows user locale at startup, just as the title's runtime does. Supports English, French, German, Italian, Spanish (Spain and Latin America), Portuguese (Brazil and Portugal), Russian, Polish, Korean and Simplified/Traditional Chinese. On systems without a suitable CJK system font, the label falls back to English. The indicator scales to the current VISE viewport and anchors to the full viewport, 4.5% from the left and 1.4% from the bottom.

The Vodka launcher backs up every page, but the number of saves it shows does not include the extra pages. Restoring a launcher backup brings back all pages from that moment, replacing the current ones.

### Overlay positioning

VISE 0.9.1 includes the fix for positioning the page indicator in stretched and ultrawide windows ([VISE PR #363](https://github.com/letilav0/VISE/pull/363)). Use VISE 0.9.1 or later with hook support.

### Removal

Close the game. Archive the extra `SPG<page>SARC...` containers outside the saves directory before removing `plugins/MoreSaveSlots.asi`. The first page and autosave retain their normal names and remain available without the mod. Keep the archived containers for reinstallation.

## Português

Adiciona oito páginas de 15 slots manuais nos menus originais de Salvar e Carregar, totalizando 120 slots e um autosave compartilhado. Use Q/E, LB/RB ou L1/R1. Os indicadores acompanham o último dispositivo utilizado e o idioma escolhido no Vodka.

### Recursos

- Até 480 slots de salvamento manual (32 páginas configuráveis).
- Troca de páginas diretamente nos menus originais de Salvar e Carregar.
- Suporte a teclado e controles Xbox e PlayStation.
- Detecção automática do dispositivo de entrada e do idioma.
- Suporte aos 13 idiomas do jogo.
- Saves existentes preservados na página 1.
- Autosave compartilhado entre todas as páginas.
- Dispensa instalador, scripts ou privilégios de administrador.
- Código aberto sob a licença MIT.

A versão 1.0.0 foi testada no Vodka 0.7.7 a 0.9.0. A versão 1.1.1 foi testada no Vodka 0.9.0 (VISE 0.9.1 e 0.9.8) e no Larp More Better 0.8.1 (VISE 0.9.8). A versão 1.1.2 foi testada no Vodka 0.9.2 (VISE 0.9.8). A versão 1.1.3 foi testada no Vodka Continued 1.1.6-beta.1 (renderizadores Native e Legacy, VISE 1.2.5). Outros projetos compatíveis com o VISE também podem funcionar.

### Instalação manual

1. Feche o jogo e faça uma cópia de segurança dos saves. Tenha o VISE compatível instalado.
2. Abra a pasta onde fica o executável do Vodka ou Larp More Better.
3. Se estiver atualizando da versão 1.0.0, remova `mods/MoreSaveSlots.dll` e `plugins/MoreSaveSlotsUI.asi` antes de instalar a 1.1.3. A DLL antiga deixou de ser usada e pode causar conflitos com a nova versão de arquivo único.
4. Extraia a pasta `plugins` do pacote nesse local, mantendo o arquivo `plugins/MoreSaveSlots.asi`.
5. Abra o jogo normalmente. Os saves existentes continuam nas páginas originais, sem conversão ou migração.

Nas próximas atualizações, basta substituir `plugins/MoreSaveSlots.asi`. O pacote não exige instalador, Python, PowerShell nem privilégios de administrador. O VISE é a única dependência externa de mod.

No Larp More Better, instale o runtime completo do VISE junto ao executável, incluindo `xinput1_4.dll`, `vise_core.dll` e `profiles/`.

### Renderizadores Native e Legacy

Use o More Save Slots 1.1.3 ou posterior com o renderizador Native do Vodka Continued 1.1.4 ou posterior. O Vodka não precisa de nenhuma modificação. A 1.1.3 foi testada em jogo no 1.1.6-beta.1. No 1.1.4 e no 1.1.5, que têm o mesmo código de saves, ela passou em testes automáticos com o código do próprio Vodka. Essas versões do Vodka não iniciam o renderizador Native com o More Save Slots 1.1.2, e a próxima versão do Vodka substitui os hooks de save dessa versão, o que deixaria as páginas extras sem proteção.

O renderizador Legacy e as versões anteriores do Vodka (com VISE ABI 1.6 ou posterior) continuam compatíveis. Neles, a 1.1.3 usa as funções de save do mesmo jeito que a 1.1.2. A 1.1.3 foi testada em jogo no renderizador Legacy do 1.1.6-beta.1, mas não nas versões anteriores do Vodka.

Alguns mods de script guardam dados próprios nos saves pelo VISE. No renderizador Native, esses dados são mantidos em todas as páginas. No Legacy e nas versões anteriores, são mantidos só na página 1 e no autosave compartilhado. Os saves em si funcionam em todas as páginas.

### Configuração e arquivos

Na pasta de dados ativa do Vodka (a que contém `7952987A`), o mod cria `MoreSaveSlots.ini` na primeira execução. Altere `Pages=8` sob `[MoreSaveSlots]` para qualquer valor de 1 a 32 e reinicie. Reduzir a quantidade oculta as páginas superiores e preserva seus saves. A cota de 256 MiB do runtime continua valendo para todas as páginas juntas, e o log mostra quanto está em uso. `MoreSaveSlots.state` guarda a página ativa; `MoreSaveSlots.log` registra diagnósticos.

Cada save ocupa uma pasta em `<data>/7952987A/saves/<usuário>/<SCID>/`. Os nomes da página 1 são `SARC0000` a `SARC0014`. As demais usam `SPG2SARC0000`, `SPG3SARC0000` etc., com o sufixo `~hash`. `SARC0015` é o autosave compartilhado. Faça backup de um save avulso copiando a pasta inteira, com o jogo fechado. Para restaurá-lo no mesmo slot/página, use o nome de pasta original e guarde uma cópia de qualquer slot ocupado antes de substituí-lo.

O mod detecta o idioma configurado no Vodka ou o idioma do usuário do Windows na inicialização. São os 13 locais listados pelo Vodka. Para chinês e coreano, usa fontes do Windows; se a fonte não estiver disponível, exibe o texto em inglês. O indicador se ajusta à área de desenho atual, inclusive em modo janela.

O launcher do Vodka faz backup de todas as páginas, mas a quantidade de saves exibida não inclui as páginas extras. Restaurar um backup pelo launcher traz de volta todas as páginas daquele momento e substitui as atuais.

### Posicionamento do indicador

O VISE 0.9.1 inclui a correção do posicionamento do indicador de páginas em janelas esticadas e ultrawide ([PR #363 do VISE](https://github.com/letilav0/VISE/pull/363)). Use VISE 0.9.1 ou posterior com suporte a hooks.

Para remover, feche o jogo e arquive os containers adicionais `SPG<page>SARC...` fora da pasta de saves antes de retirar `plugins/MoreSaveSlots.asi`. Seus saves da página 1 e o autosave continuarão acessíveis normalmente.

## Build from source

From an x64 Visual Studio Developer Command Prompt with the Windows SDK installed, run `Build.cmd`. The mod and the bundled MinHook and VISE headers build locally without Python or a package manager. The output is placed in `dist/plugins/`. Run `tests/Run.cmd` after building to run the save-routing tests.

The original mod code is MIT-licensed; third-party notices follow. Patches and issues are welcome.

## MIT license

MIT License

Copyright (c) 2026 More Save Slots contributors

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.

## Third-party notices

The binary contains MinHook and portions of VISE's MIT-licensed SDK/controller support. VISE itself is a separate dependency. No game data or game assets are distributed.

### MinHook

﻿MinHook - The Minimalistic API Hooking Library for x64/x86
Copyright (C) 2009-2017 Tsuda Kageyu.
All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions
are met:

 1. Redistributions of source code must retain the above copyright
    notice, this list of conditions and the following disclaimer.
 2. Redistributions in binary form must reproduce the above copyright
    notice, this list of conditions and the following disclaimer in the
    documentation and/or other materials provided with the distribution.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
"AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED
TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A
PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER
OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

---

Portions of this software are Copyright (c) 2008-2009, Vyacheslav Patkov.

Hacker Disassembler Engine 32 C
Copyright (c) 2008-2009, Vyacheslav Patkov.
All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions
are met:

 1. Redistributions of source code must retain the above copyright
    notice, this list of conditions and the following disclaimer.
 2. Redistributions in binary form must reproduce the above copyright
    notice, this list of conditions and the following disclaimer in the
    documentation and/or other materials provided with the distribution.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
"AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED
TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A
PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE REGENTS OR
CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

-------------------------------------------------------------------------------
Hacker Disassembler Engine 64 C
Copyright (c) 2008-2009, Vyacheslav Patkov.
All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions
are met:

 1. Redistributions of source code must retain the above copyright
    notice, this list of conditions and the following disclaimer.
 2. Redistributions in binary form must reproduce the above copyright
    notice, this list of conditions and the following disclaimer in the
    documentation and/or other materials provided with the distribution.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
"AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED
TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A
PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE REGENTS OR
CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

### VISE

MIT License

Copyright (c) 2026 letilav0

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
