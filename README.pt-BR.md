<p align="center">
  <a href="https://ecris.cc"><img src="dist/gramsci/logo_ecris-readme.png" alt="ECrIS - espaço de criação e investigação sonora" height="110"></a>
  &nbsp;&nbsp;&nbsp;&nbsp;
  <img src="dist/gramsci/gramsci-readme.png" alt="gr.amsci" height="110">
</p>

# pd-gramsci

**GRAMSCI**: *General Resources and Apparatuses for Modeling, Sketching and Composing Interactions*.

Objetos de interface gráfica (além de objetos de controle e de sinal) para **Pure Data** (Vanilla 0.55+) e **plugdata**, em C++17, sem Lua e sem bibliotecas de terceiros em tempo de execução. Cada objeto compila para um único binário a partir do núcleo header-only `src/core/gramsci.hpp`, e o mesmo binário roda no Pure Data Vanilla e no plugdata.

> English version: [`README.md`](README.md).

- **Objetos**: sliders, knobs, medidores, buffers e players, um webview, ferramentas de Ambisonics e de espacialização, blocos de modelagem física, um sequenciador, um objeto de agente de IA e mais. O catálogo (categorias e resumos de uma linha) é `docs/catalog.toml`; cada objeto tem um helpfile, `dist/gramsci/<nome>-help.pd`. Comece por `dist/gramsci/gramsci-help.pd`.
- **Propriedades**: todo objeto configurável tem painel de propriedades (diálogo no Vanilla, painel nativo ou Inspector no plugdata), feito a partir da mesma declaração dos argumentos de criação.
- **Índices** começam em 0 em tudo o que o usuário vê ou envia, exceto os números dos canais da placa de som em `gr.adc~` e `gr.dac~`, que começam em 1 como em `adc~` e `dac~`.

## Instalar uma versão pronta

1. Baixe o pacote do seu sistema (`gramsci-macos.zip`, `gramsci-linux-amd64.tar.gz` ou `gramsci-windows-amd64.zip`) e descompacte.
2. Ponha a pasta `gramsci` numa pasta onde o Pure Data procura (por exemplo `~/Documents/Pd/externals`) ou acrescente-a em *Preferências > Caminho*. No plugdata, acrescente-a aos caminhos de busca (a 0.9.3 e a 0.9.4 guardam essa configuração separadamente).
3. Mantenha a pasta inteira: os objetos acham seus programas auxiliares, temas, filtros e exemplos ao lado dos binários.
4. **O macOS e o Windows podem recusar os arquivos no começo**; veja [Fazer o macOS e o Windows confiarem nos binários](#fazer-o-macos-e-o-windows-confiarem-nos-binários).

| | macOS | Windows | Linux |
|---|---|---|---|
| Extensão dos objetos | `.d_fat` (arm64 + x86_64, macOS 11+) | `.m_amd64` | `.l_amd64` (glibc 2.38+) |
| Auxiliar do `gr.webview` | `webview_host` (WKWebView) | `webview_host.exe` (WebView2) | `webview_host.l_amd64` (WebKitGTK) |
| Auxiliar da janela do `gr.agent` | `gr_agent_host` | `gr_agent_host.exe` (WebView2) | navegador, via Python 3.9+ (`@mode python`) |
| `gr.movie~` | AVFoundation | Media Foundation | bibliotecas FFmpeg do sistema |

As extensões são diferentes, então os binários dos três sistemas podem ficar na mesma pasta.

## O que é preciso para compilar

Só é preciso para compilar do código-fonte; os pacotes prontos já trazem os binários.

| | macOS | Windows | Linux |
|---|---|---|---|
| Compilador | Apple clang (C++17), do Xcode ou das Command Line Tools (`xcode-select --install`) | [MSYS2](https://www.msys2.org/) UCRT64: `mingw-w64-ucrt-x86_64-gcc` e `mingw-w64-ucrt-x86_64-make` | `g++` ou `clang++` (C++17) e `make` |
| Pure Data | os cabeçalhos vêm junto; não precisa do Pd para compilar | Pure Data Vanilla 0.55+ de 64 bits, para o `pd.dll` da ligação (padrão `C:/Program Files/Pd/bin/pd.dll`) | os cabeçalhos vêm junto |
| `gr.webview` | nada a mais (WKWebView) | SDK do WebView2: `python tools/get_webview2.py` (cabeçalho e `WebView2Loader.dll`; o usuário final precisa do WebView2 Runtime, que já vem no Windows 11) | `pkg-config`, WebKitGTK 4.1 (2.40+) e GTK 3 (pacotes de desenvolvimento) |
| `gr.movie~` | nada a mais | nada a mais | `pkg-config` e pacotes de desenvolvimento do FFmpeg (6.1 ou mais novo) |
| Outros | Python 3 (só exemplos e ferramentas) | Python 3 para baixar o WebView2 | Python 3 (só exemplos e ferramentas) |

Pacotes no Linux:

| | Arch / Manjaro | Debian / Ubuntu |
|---|---|---|
| WebKitGTK | `webkit2gtk-4.1` | `libwebkit2gtk-4.1-dev` |
| FFmpeg | `ffmpeg` | `libavformat-dev libavcodec-dev libavutil-dev libswscale-dev libswresample-dev` |

Sem as bibliotecas opcionais o `make` avisa e pula só o `gr.webview` e o `gr.movie~` (no Windows, também a janela do `gr.agent`, que então usa `@mode python`); o resto é compilado.

## Como compilar

```sh
make            # gera os binários em dist/gramsci/
make clean      # apaga os binários do sistema de destino
```

### macOS

```sh
make                          # universal arm64 + x86_64, macOS 11+
make MAC_ARCHS=arm64          # só uma arquitetura (extensão .d_arm64)
make MACOS_MIN=12.0           # outro alvo mínimo
```

Saída: os externals `*.d_fat` e os auxiliares `webview_host`, `gr_agent_host` e `gr_server_host` em `dist/gramsci/`.

### Windows

Num terminal **UCRT64** do MSYS2 (ou no PowerShell, com `C:\msys64\ucrt64\bin` no `PATH`):

```sh
python tools/get_webview2.py                       # uma vez, para o gr.webview e a janela do gr.agent
mingw32-make                                       # PD_DLL padrão: C:/Program Files/Pd/bin/pd.dll
mingw32-make PD_DLL="D:/Pd/bin/pd.dll"             # Pd instalado em outro lugar
```

Os externals são ligados estaticamente ao runtime do compilador, então não precisam das DLLs do MSYS2. O plugdata carrega o próprio `Pd.dll` quando um external pede `pd.dll`, e os mesmos arquivos servem aos dois programas.

### Linux

```sh
make CXX=g++
```

O `gr.movie~` carrega as bibliotecas FFmpeg do sistema quando abre o primeiro arquivo, e cada versão principal do FFmpeg pede um build próprio (`libavcodec.so.60` = 6.1, `.61` = 7, `.62` = 8, `.63` = 9). Recompile depois de uma atualização que troque a versão principal: `make clean && make CXX=g++`. Um binário Linux exige a glibc da máquina onde foi compilado, ou mais nova.

Se a página do `gr.webview` ficar em branco com placa NVIDIA, inicie o Pure Data com `WEBKIT_DISABLE_DMABUF_RENDERER=1`.

### Compilação cruzada e os três sistemas

`PLATFORM` (`darwin`, `linux`, `windows`) escolhe o destino e `CXX`, o compilador cruzado:

```sh
make PLATFORM=windows CXX=x86_64-w64-mingw32ucrt-g++ PD_DLL=/caminho/pd.dll
```

O destino macOS só compila num Mac. Binários de Linux e de Windows podem ser gerados num Mac, Linux ou WSL com Docker: um contêiner Linux para `PLATFORM=linux` (a glibc da imagem é a mínima dos binários; o Ubuntu 24.04 dá 2.38) e um contêiner Fedora 42 com o MinGW-w64 UCRT (`dnf install make ucrt64-gcc-c++ ucrt64-winpthreads-static unzip`, mais o `pd.dll` oficial do Pd 0.55 para a ligação e um link `eventtoken.h` > `EventToken.h` na pasta de cabeçalhos do MinGW) para `PLATFORM=windows` (`make PLATFORM=windows CXX=x86_64-w64-mingw32ucrt-g++ PD_DLL=/caminho/pd.dll`). Rode o `make` dentro do contêiner com o repositório montado; por exemplo, para Linux:

```sh
docker run --rm --platform linux/amd64 -v "$PWD:/src" -w /src ubuntu:24.04 sh -c '
  apt-get update && apt-get install -y g++ make pkg-config libwebkit2gtk-4.1-dev \
    libavformat-dev libavcodec-dev libavutil-dev libswscale-dev libswresample-dev &&
  make -j$(nproc) CXX=g++'
```

Os três sistemas usam extensões diferentes, então os resultados podem ficar lado a lado em `dist/gramsci/`. Para fazer um pacote por sistema, compacte (zip no macOS e no Windows, tar no Linux) a pasta `dist/gramsci` deixando só os binários daquele sistema.

## Fazer o macOS e o Windows confiarem nos binários

Os objetos são código nativo mais alguns programas auxiliares que o Pure Data ou o plugdata iniciam: `webview_host` (o renderizador de páginas do `gr.webview`), `gr_agent_host` (a janela do `gr.agent`) e `gr_server_host`. Os sistemas operacionais desconfiam de código baixado e não assinado. Isso não é defeito dos objetos, mas os arquivos precisam de uma assinatura ou do seu consentimento explícito.

### macOS

Tudo o que se baixa com um navegador recebe uma marca de *quarentena*. O Gatekeeper então se recusa a carregar uma biblioteca ou a executar um programa em quarentena que não esteja assinado com um certificado **Developer ID** e **notarizado** pela Apple. Sintomas típicos: "*gr.slider.d_fat não pode ser aberto porque não foi possível verificar o desenvolvedor*", "*... está danificado e não pode ser aberto*", ou a página do `gr.webview` em branco porque o `webview_host` nunca inicia.

**Se você compilou ou só quer usar** (sem conta na Apple): tire a marca da pasta descompactada, uma vez.

```sh
xattr -dr com.apple.quarantine /caminho/para/gramsci
```

Arquivos compilados no seu próprio Mac nunca ficam em quarentena. No Apple Silicon o ligador já acrescenta uma assinatura ad hoc; se você copiar ou alterar um binário e o macOS o encerrar, assine de novo: `codesign --force --sign - /caminho/para/arquivo.d_fat`.

**Se você publica binários para outras pessoas** (exige o Apple Developer Program, US$ 99 por ano): assine todo arquivo Mach-O com um certificado *Developer ID Application*, hardened runtime e carimbo de tempo seguro, e depois notarize.

1. Instale o certificado no Chaveiro e confira: `security find-identity -v -p codesigning` deve listar `Developer ID Application: Seu Nome (TEAMID)` (certificados "Apple Development" não bastam).
2. Crie uma senha específica de app em appleid.apple.com e guarde as credenciais uma vez:

   ```sh
   xcrun notarytool store-credentials gramsci-notary --apple-id SEU_APPLE_ID --team-id SEU_TEAMID
   ```
3. Compile, assine, empacote, envie e confira:

   ```sh
   make
   ID="Developer ID Application: Seu Nome (TEAMID)"
   # todo arquivo Mach-O: externals, dylibs e os programas auxiliares
   find dist/gramsci -type f | while read -r f; do
     file -b "$f" | grep -q Mach-O && codesign --force --timestamp --options runtime --sign "$ID" "$f"
   done
   find dist/gramsci -type f | while read -r f; do
     file -b "$f" | grep -q Mach-O && codesign --verify --strict "$f"
   done
   ditto -c -k --keepParent dist/gramsci gramsci-macos.zip
   xcrun notarytool submit gramsci-macos.zip --keychain-profile gramsci-notary --wait
   ```

   Se o resultado não for `Accepted`, `xcrun notarytool log <id> --keychain-profile gramsci-notary` aponta o arquivo recusado. Para conferir como um usuário: descompacte o zip em algum lugar, ponha a marca de quarentena (`xattr -w com.apple.quarantine "0081;00000000;teste;" <pasta>/gramsci/webview_host`) e rode `spctl -a -vvv -t exec <pasta>/gramsci/webview_host`.

Um `.zip` não carrega o ticket da notarização; o Gatekeeper o busca pela internet na primeira vez. Para máquinas sem rede, entregue um `.dmg` assinado e carimbado (`xcrun stapler staple gramsci.dmg`). Os auxiliares não precisam de *entitlements* especiais. O Pure Data e o plugdata são apps com hardened runtime; externals assinados são o caminho suportado para carregar código de terceiros neles, mas isso não foi verificado em todas as versões do Pd e do plugdata.

### Windows

O Windows não tem notarização. Arquivos vindos de um navegador carregam a *Mark of the Web*, e o **SmartScreen** avisa sobre programas não assinados ("*O Windows protegeu seu computador*"); as DLLs dos externals (`*.m_amd64`) são carregadas pelo Pure Data sem esse aviso, mas os programas auxiliares (`webview_host.exe`, `gr_agent_host.exe`) podem ser bloqueados, e antivírus às vezes marcam executáveis não assinados.

**Para usar os arquivos:** desbloqueie a pasta inteira uma vez, no PowerShell:

```powershell
Get-ChildItem -Recurse C:\caminho\para\gramsci | Unblock-File
```

(ou clique com o botão direito no `.zip` baixado > Propriedades > *Desbloquear*, **antes** de descompactar). Se o SmartScreen ainda avisar sobre um auxiliar, escolha *Mais informações > Executar assim mesmo*. Arquivos compilados na sua própria máquina não são marcados.

**Para publicar:** assine os executáveis e as DLLs com um certificado de assinatura de código Authenticode (um `.pfx` de uma autoridade como DigiCert ou Sectigo). Um certificado EV elimina o aviso do SmartScreen de imediato; um OV constrói reputação com o tempo.

```sh
brew install osslsigncode                      # ou o pacote do seu Linux
for f in dist/gramsci/*.m_amd64 dist/gramsci/webview_host.exe dist/gramsci/gr_agent_host.exe; do
  osslsigncode sign -pkcs12 certificado.pfx -pass "$PFX_PASSWORD" -n pd-gramsci \
    -t http://timestamp.digicert.com -h sha256 -in "$f" -out "$f.signed" && mv "$f.signed" "$f"
done
osslsigncode verify dist/gramsci/webview_host.exe     # depois compacte a pasta de novo
```

Para um certificado em token USB (comum nos EV), rode `signtool sign /fd sha256 /tr http://timestamp.digicert.com /td sha256 /a <arquivo>` no Windows sobre os mesmos arquivos.

### Linux

Nenhuma assinatura é exigida. Para que os usuários possam conferir o download, publique uma soma ao lado do pacote (`shasum -a 256 gramsci-linux-amd64.tar.gz`) e, se quiser, uma assinatura GPG destacada. O auxiliar `webview_host.l_amd64` precisa de uma sessão gráfica (Wayland ou X11).

## plugdata

Os binários são os mesmos do Pure Data Vanilla; o objeto reconhece o programa em tempo de execução. As propriedades abrem no painel nativo (0.9.3: Shift+Option+clique ou a mensagem `properties`) ou no Inspector (0.9.4). Os objetos de imagem (`gr.webview`, `gr.movie~`, `gr.sonogram~`) mandam a imagem direto para a textura do objeto no macOS (0.9.3 e 0.9.4), no Windows (0.9.4) e no Linux x86_64 (0.9.4, não testado no programa real). Isso depende do interior do plugdata e pode deixar de funcionar em outra versão; `GRAMSCI_PLUGDATA_GPU=0` desliga.

## `gr.webview`

Renderiza páginas HTML5, Canvas, WebGL, p5.js e three.js num processo separado (WKWebView, WebView2 ou WebKitGTK), que nunca bloqueia o áudio.

```
[gr.webview página.html|URL @width 480 @height 300 @guifps 24]
```

Mensagens: `url <endereço>`, `readfile <arquivo>`, `html <texto>`, `back`, `forward`, `reload`, `size <l> <a>`, `guifps`, `js <código>`, `properties`. Qualquer outra chega à página em `window.pd.onMessage((sel, ...args) => ...)`; a página responde com `window.pd.send('seletor', ...)`. Parâmetros nomeados compartilhados entre JavaScript e Pd:

```js
const freq = pd.param('freq', 440, {min: 20, max: 2000});
freq.onChange(v => { /* ... */ });
freq.set(880);       // muda no JS e avisa o Pd ("freq 880")
```

Exemplos: `dist/gramsci/examples/p5-index.pd`, `three-index.pd` e `examples/params/`.

## `gr.agent`

Um objeto que conversa com uma ferramenta de IA que você já usa (`claude`, `opencode`, `gemini`, `agy`, Ollama no seu computador ou um servidor compatível com a API da OpenAI) para explicar, corrigir e gerar patches. Nada é enviado antes de você aceitar o aviso de segurança mostrado no primeiro uso, e os pedidos e o conteúdo do patch vão para o serviço de IA escolhido, com os custos e as regras de privacidade dele. Veja o helpfile `gr.agent-help.pd`, [`src/agent/SAFETY.md`](src/agent/SAFETY.md) e [`src/agent/NOTICE.md`](src/agent/NOTICE.md).

## Estrutura do repositório

```text
src/core/gramsci.hpp     núcleo header-only: rasterizador SDF, PNG, SVG/Lucide, backends Pd Vanilla e plugdata
src/objects/             um .cpp por objeto
src/webview/             programas auxiliares (WKWebView, WebView2, WebKitGTK) e memória compartilhada
src/agent/               auxiliares do gr.agent (C++ e Python), página e instruções
src/third_party/         cabeçalhos do Pure Data, stb_truetype, nlohmann/json
dist/gramsci/            pasta autossuficiente: helpfiles, exemplos, temas (os binários são gerados aqui)
docs/                    catálogo de objetos e fontes do site
tools/get_webview2.py    baixa o SDK do WebView2 para compilar no Windows
```

## Material de terceiros incluído

- Filtros binaurais (`dist/gramsci/gr_amb/irsOrd*.wav`): derivados do conjunto [SADIE II](https://www.york.ac.uk/sadie-project/database.html), sujeito D1 (Neumann KU 100), University of York, Apache 2.0, com as modificações descritas em `dist/gramsci/gr_amb/NOTICE.md`.
- FdnReverb do [IEM Plug-in Suite](https://github.com/kronihias/IEMPluginSuite) (Sebastian Grill, Daniel Rudrich, IEM Graz, GPL-3.0), adaptado sem JUCE; aviso em `src/objects/NOTICE.md`.
- [JSON for Modern C++](https://github.com/nlohmann/json) (MIT), [stb_truetype](https://github.com/nothings/stb) (domínio público ou MIT), ícones do [Lucide](https://lucide.dev) (ISC), [p5.js](https://p5js.org/) 1.9.4 (LGPL 2.1), three.js r149, [tkdnd](https://github.com/petasis/tkdnd) 2.9.5 (licença permissiva em `license.terms`) e os cabeçalhos do [Pure Data](https://puredata.info/).
- O SDK do [WebView2](https://learn.microsoft.com/microsoft-edge/webview2/) da Microsoft (BSD) não está no repositório; `tools/get_webview2.py` o baixa para `src/third_party/webview2/` nas compilações para Windows.

## Licença

O `pd-gramsci` é distribuído sob a **GNU General Public License v3.0 ou posterior** ([`LICENSE`](LICENSE)). Os avisos de terceiros estão em [`src/objects/NOTICE.md`](src/objects/NOTICE.md), [`src/agent/NOTICE.md`](src/agent/NOTICE.md) e [`dist/gramsci/gr_amb/NOTICE.md`](dist/gramsci/gr_amb/NOTICE.md).
