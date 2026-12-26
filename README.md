# ATS Mini – Online Edition

![](docs/source/_static/esp32-si4732-ui-theme.jpg)

Fork do firmware [ATS Mini](https://github.com/esp32-si4732/ats-mini) (v2.50) para o receptor de bolso **ESP32-S3 + SI4732**, com recursos que usam o Wi-Fi do rádio: grade de emissoras no ar com medição de sinal, propagação de HF, DX Cluster, APRS-IS e previsão do tempo.

Todo o resto do firmware original continua igual (bandas, SSB, memórias, EiBi, interface web, OTA, CAT, Bluetooth etc.). Consulte a [documentação original](https://esp32-si4732.github.io/ats-mini/) para o funcionamento geral.

> *English summary at the end of this file.*

## Recursos novos

Todos ficam no **menu principal**, antes de *Settings*. Com exceção do jogo, precisam do rádio conectado a uma rede Wi-Fi com internet (modo *AP+Connect* ou *Connect*).

| Menu | O que faz |
|---|---|
| **On Air** | Lista as emissoras de ondas curtas (2,3–26,1 MHz) que estão na grade da EiBi **agora**, ordenadas por chance de recepção: área-alvo (América do Sul/Latina/Américas/Brasil, marcadas com `*`), idioma, dia ou noite no seu local, fluxo solar e índice K. A linha **"Medir sinais agora"** sintoniza cada frequência, mede o SNR e reordena a lista pelo **sinal real** recebido. Clicar numa emissora sintoniza em AM. |
| **HF Prop** | Dados solares (SFI, manchas solares, índices A e K, raio-X, campo geomagnético, ruído), condições de 80–40, 30–20, 17–15 e 12–10 m de dia e de noite, e nascer/pôr do sol no seu local. Atualiza a cada 30 min. |
| **DX Cluster** | Cliente telnet de DX Cluster. Ao abrir, pede os últimos 30 spots e continua recebendo os novos. Mostra só o que o rádio sintoniza (até 30 MHz). Clicar num spot sintoniza na frequência e no modo provável (CW/SSB → LSB abaixo de 10 MHz e USB acima, digitais → USB, radiodifusão → AM). |
| **APRS** | Cliente APRS-IS somente leitura (`pass -1`, não precisa de passcode), com filtro por raio em volta da sua localização. Mostra indicativo, símbolo, distância, rumo e tempo desde o último pacote. Decodifica posições normais, comprimidas, Mic-E, objetos e itens. |
| **Weather** | Condições atuais e previsão de 3 dias da [Open-Meteo](https://open-meteo.com/) (não precisa de chave de API). Atualiza a cada 10 min. |
| **Satellites** | Próximas passagens dos satélites escolhidos (padrão: ISS e SO-50) sobre a sua localização, calculadas no rádio com o modelo SGP4 e elementos orbitais (TLE) da [CelesTrak](https://celestrak.org/), atualizados uma vez por dia. Mostra horário local, elevação máxima e duração. Durante a passagem, mostra azimute e elevação ao vivo. **Avisa** alguns minutos antes de cada passagem, em qualquer tela. O SI4732 não recebe VHF/UHF: o alerta serve para ouvir num rádio de 2 m/70 cm. |
| **Spectrum** | Analisador de espectro visual da faixa do SI4732 (AM 150 kHz–30 MHz ou FM 64–108 MHz, dentro da banda atual). Varre continuamente e mostra o traço ao vivo, o pico máximo, um marcador com frequência e dBµV e uma cascata (waterfall) com o histórico das varreduras. Girar move o marcador, o centro ou a largura; o clique troca o que o encoder ajusta. O áudio fica mudo enquanto a tela está aberta. Não funciona em LSB/USB. |
| **2.4 GHz** | Analisador da faixa de 2,4 GHz usando o rádio do próprio ESP32-S3. **Wi-Fi:** redes encontradas desenhadas como curvas de 20 MHz sobre os canais 1–13, com intensidade (dBm), canal mais livre entre 1, 6 e 11 e detalhes da rede selecionada. **Bluetooth LE:** lista de dispositivos com nome, endereço e sinal. O clique alterna entre as duas vistas. Mostra redes e dispositivos decodificados, e não o espectro de RF bruto (fornos de micro-ondas e outras interferências não aparecem). |
| **Zumbido** | Joguinho **Zumbido DX**: a abelha nervosa corre sobre o dial e pula torres de antena (e, mais adiante, desvia de raios de QRM). Clique ou gire para pular. O recorde fica salvo no rádio. Funciona sem Wi-Fi, e o rádio continua tocando enquanto você joga. |

### Controles nas telas novas

- **Girar**: rola a lista.
- **Clique**: ação da linha selecionada (sintonizar, medir, atualizar).
- **Segurar ~1 s**: sai da tela. Segurar 2 s ou mais apaga a tela (sleep), como no firmware original.

### Configuração: página **Online** da interface web

| Campo | Uso |
|---|---|
| Callsign | Login no DX Cluster e no APRS-IS (somente leitura) |
| Latitude / Longitude | Graus decimais, negativo para Sul/Oeste. Usado pelo tempo, APRS, On Air e HF Prop |
| DX Cluster host/porta | Padrão `dxc.ve7cc.net:23`. Se o cluster recusar o login, tente `telnet.reversebeacon.net:7000` |
| APRS-IS servidor/porta/raio | Padrão `rotate.aprs2.net:14580`, 50 km |
| Satellites | Números NORAD separados por vírgula (até 10), minutos de antecedência do alerta (0 desliga) e elevação mínima |
| Stay Connected | Mantém o DX Cluster/APRS coletando com a tela fechada. Sem essa opção, a conexão cai 2 minutos depois de sair da tela, para reduzir o ruído do Wi-Fi em AM/OC |

### EiBi

A grade agora guarda também **idioma** e **área-alvo** de cada transmissão (as colunas são detectadas pelo cabeçalho do arquivo). O formato do arquivo local mudou (`/schedules2.bin`), então **depois de instalar rode *Settings → Load EiBi***.

## Instalação

Use os binários do build **OSPI** para módulos ESP32-S3 com PSRAM octal (ex.: N16R8) ou **QSPI** para PSRAM quad, como no firmware original.

**Pelo navegador (mantém memórias e configurações):** interface web → **Update** → envie o `ats-mini.ino.bin` (ou `*-ota.bin`) da sua variante.

**Pelo esptool (também mantém as configurações):**

```shell
esptool --chip esp32s3 --port COM4 --baud 921600 write-flash \
  0x0 ats-mini.ino.bootloader.bin 0x8000 ats-mini.ino.partitions.bin \
  0xe000 boot_app0.bin 0x10000 ats-mini.ino.bin
```

> Gravar um `merged.bin` em `0x0` apaga as memórias e as configurações (a partição `settings` fica no fim da flash).

> O item **Settings → Update FW** baixa a versão **oficial** do GitHub do projeto original e remove os recursos deste fork. Para atualizar este fork, use a página **Update** com um binário deste repositório.

## Compilação

Igual ao projeto original (veja [Development](https://esp32-si4732.github.io/ats-mini/development.html)):

```shell
arduino-cli compile --jobs 8 --profile esp32s3-ospi -e ats-mini
arduino-cli compile --jobs 8 --profile esp32s3-qspi -e ats-mini
```

As versões da plataforma e das bibliotecas estão em `ats-mini/sketch.yaml`. Nenhuma biblioteca nova foi adicionada.

## Arquivos alterados em relação ao v2.50

| Arquivo | Alteração |
|---|---|
| `ats-mini/Online.cpp`, `Online.h` | Novo: On Air, HF Prop, DX Cluster, APRS-IS, Weather, Satellites e o jogo Zumbido DX |
| `ats-mini/src/sgp4/` | Biblioteca SGP4 de Hopperpop (MIT), incluída sem alterações |
| `ats-mini/PageOnline.h` | Novo: página web **Online** |
| `ats-mini/EIBI.cpp`, `EIBI.h` | Idioma e área-alvo nas entradas, `eibiForEachNow()` |
| `ats-mini/Menu.cpp`, `Menu.h` | Novos itens do menu e comandos |
| `ats-mini/Draw.cpp`, `ats-mini.ino` | Telas cheias, tick dos clientes de rede, inicialização |
| `ats-mini/Web.cpp`, `PageCommon.h` | Rotas e link da página Online |
| `ats-mini/Makefile`, `changelog/` | Novos arquivos e notas de versão |

## Limitações conhecidas

- Toda a parte de rede roda no laço principal: a conexão com servidores e as atualizações de tempo e propagação travam a interface por alguns segundos (mostra "Atualizando...").
- A medição do **On Air** deixa o áudio mudo enquanto varre (de 20 a 40 s para 60 emissoras). Apertar o botão interrompe.
- O SI4732 não entrega IQ: o **Spectrum** e a cascata são montados ponto a ponto, então cada varredura leva alguns segundos.
- O analisador de **2.4 GHz** usa varredura de Wi-Fi e escuta de anúncios BLE, e não amostras de RF. O Bluetooth precisa estar em *Off* em Settings para a lista BLE funcionar. O ranking do On Air é uma heurística mais a medição de SNR, não uma previsão do tipo VOACAP.
- Alguns DX Clusters aceitam apenas indicativos de radioamador.
- O Wi-Fi ligado gera ruído em AM e OC.

## Fontes de dados

- Grade de emissoras: [EiBi](http://www.eibispace.de/)
- Previsão do tempo: [Open-Meteo](https://open-meteo.com/)
- Dados solares e condições de banda: [hamqsl.com](https://www.hamqsl.com/) (N0NBH)
- APRS: [APRS-IS](https://www.aprs2.net/)
- Elementos orbitais (TLE): [CelesTrak](https://celestrak.org/), cálculo com a biblioteca [Sgp4-Library](https://github.com/Hopperpop/Sgp4-Library) (MIT)
- DX Cluster: o nó configurado (padrão VE7CC)

Respeite os termos de uso de cada serviço.

## Créditos e licença

Baseado no firmware **ATS Mini** de [esp32-si4732/ats-mini](https://github.com/esp32-si4732/ats-mini) (Max Arnold R9UCL, Marat Fayzullin e colaboradores), que por sua vez se baseia em:

* Volos Projects: https://github.com/VolosR/TEmbedFMRadio
* PU2CLR, Ricardo: https://github.com/pu2clr/SI4735
* Ralph Xavier: https://github.com/ralphxavier/SI4735
* Goshante: https://github.com/goshante/ats20_ats_ex
* G8PTN, Dave: https://github.com/G8PTN/ATS_MINI

Projeto de hardware original: Sunnygold e Zooc.

Licença **MIT**, a mesma do projeto original (veja [LICENSE](LICENSE)).

---

## English summary

Fork of ATS Mini v2.50 for the ESP32-S3 + SI4732 pocket receiver that adds Wi-Fi features to the main menu:

- **On Air**: stations scheduled now (EiBi), ranked by target area, language, day/night at the receiver and solar data; a one-click sweep measures every frequency and re-sorts the list by real SNR. Click to tune.
- **HF Prop**: solar indices and band conditions (hamqsl.com) plus local sunrise/sunset.
- **DX Cluster**: telnet client with spot history; click a spot to tune with a sensible mode.
- **APRS**: read-only APRS-IS client with a range filter (uncompressed, compressed, Mic-E, objects, items).
- **Weather**: Open-Meteo current conditions and 3-day forecast.
- **Satellites**: upcoming passes (SGP4 with CelesTrak TLEs) over your location, live az/el during a pass and an alert before each pass on any screen.
- **Spectrum**: visual spectrum analyzer for the SI4732 range (live trace, peak hold, marker, waterfall).
- **2.4 GHz**: Wi-Fi channel view (networks as 20 MHz curves, best channel) and a Bluetooth LE device list, using the ESP32-S3 radio.
- **Zumbido**: *Zumbido DX*, an original endless-runner mini game (the angry radio bee jumps antenna masts and dodges QRM). Works offline; the high score is saved.

Configure callsign, location and servers on the new **Online** web page. Reload the EiBi schedule after installing (the local file now stores language and target area). Build and flashing work exactly like upstream; *Settings → Update FW* installs the official upstream release, which removes these features. MIT licensed, like the original project.
