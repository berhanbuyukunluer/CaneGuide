# ![CaneGuide — local vibration alerts and spoken scene descriptions](docs/caneguide.svg)

[English](#english) | [Türkçe](#türkçe)　·　[Wiring / Şema](docs/wiring.svg)　·　[Tests & benchmarks](docs/TEST_AND_BENCHMARKS.md)　·　[Firmware](firmware/CaneGuide_Main)　·　[FastAPI](app/main.py)

![ESP32-S3](https://img.shields.io/badge/ESP32--S3-N16R8-12635d?logo=espressif&logoColor=white)
![FastAPI](https://img.shields.io/badge/FastAPI-Python-00786f?logo=fastapi&logoColor=white)
![OpenAI](https://img.shields.io/badge/OpenAI-Whisper%20%2B%20Vision-334155)
![AWS EC2 and Polly](https://img.shields.io/badge/AWS-EC2%20%2B%20Polly-995100)
![Optional S3](https://img.shields.io/badge/S3-optional-526475)
![IoT](https://img.shields.io/badge/IoT-155d80)
![Assistive Tech](https://img.shields.io/badge/Assistive%20Tech-5c4286)

## English

**CaneGuide gives two kinds of feedback.** A nearby obstacle triggers vibration in the handle. For more detail, hold the button and ask a question in Turkish, such as *“Kapı açık mı?”* (“Is the door open?”). Release it to send the recording and a single camera frame. The speaker plays a short answer in Turkish.

> [!WARNING]
> This course prototype must not be used as a standalone navigation device. The language model describes the scene. Only the local sensor task controls the vibration motor. Silence does not mean the path is clear.

### What works without Wi-Fi?

The ESP32-S3 starts a dedicated FreeRTOS task before it connects to Wi-Fi. The task polls the VL53L0X every **100 ms** and keeps running during network outages, uploads and playback.

| Sensor reading | Vibration |
| --- | --- |
| Below 60 cm | Pulses for 200 ms, pauses for 500 ms, repeats |
| 60–70 cm, inclusive | Keeps the previous state to avoid rapid switching |
| Above 70 cm or invalid reading | Stops |

The OLED shows distance, Wi-Fi connectivity and device state. Spoken descriptions require a connection to the backend.

### From a question to a spoken answer

```text
ESP32-S3 N16R8
  |-- VL53L0X --> local distance task --> BC337 --> vibration motor
  |-- SSD1306 <-- distance, connection and device state
  |
  +-- INMP441 + OV2640 -- Wi-Fi (WAV + JPEG) --> FastAPI on AWS EC2
                                                    |
                                     Whisper STT --> Vision LLM
                                                        |
                                                 Polly (Filiz)
                                                        |
      Speaker <-- MAX98357A <-- I2S <-- ESP32-S3 <-- WAV over Wi-Fi
```

[Whisper and the vision model](app/services/pipeline.py) share a 20-second deadline. The model receives the transcript and photo together. If the frame is too dark or incomplete, it can request another shot through `needs_new_frame` and `clarification`. Polly reads `answer_text` aloud.

| [Device API](app/main.py) | What happens |
| --- | --- |
| `POST /v1/query` | FastAPI checks the JPEG, audio and request ID. A successful response includes the transcript, structured result and audio URL. |
| `GET /v1/audio/{request_id}.wav` | The device streams 16 kHz, 16-bit mono PCM audio. |
| `POST /v1/status` | The device reports `played` or `failed` for the same request. |

[SQLite](app/database.py) records the query, processing time and playback status. FastAPI serves WAV files from local storage. S3 is an option for future storage. The repository also includes an [App Runner configuration](apprunner.yaml).

### Hardware and wiring

The **ESP32-S3 N16R8** uses separate interfaces for the camera, microphone and speaker. The distance sensor and OLED share one I²C bus. The diagram follows the [firmware pin map](firmware/CaneGuide_Main/config.h). Match the GPIO labels on your board regardless of connector order.

![CaneGuide wiring reference showing the camera, microphone, amplifier, shared I²C bus, push button and BC337 motor driver connected to the ESP32-S3](docs/wiring.svg)

[Open the full-size vector diagram](docs/wiring.svg) · Arrows show signal direction. Solid dots mark junctions. Wires that cross at a bridge are separate.

<details>
<summary><strong>Electrical notes and reference circuit</strong></summary>

- **Power.** The diagram assumes a common ground for the ESP32, modules and motor supply. Check each board's supply and logic levels before wiring. The power distribution and component values have not been verified against the physical prototype.
- **Motor.** The dashed section shows a [reference driver](https://docs.arduino.cc/learn/electronics/transistor-motor-control/). GPIO 47 drives the [BC337](https://www.onsemi.com/pdf/datasheet/bc337-fsc-d.pdf) through a base resistor. The flyback diode sits across the motor with its cathode (K) at the positive supply.
- **Audio.** Connect the speaker between the [MAX98357A outputs](https://www.analog.com/media/en/technical-documentation/data-sheets/MAX98357A-MAX98357B.pdf#page=30). Neither speaker lead goes to ground. The microphone uses GPIO 3, 45 and 46. Check their levels at reset because the [ESP32-S3 samples these pins at startup](https://docs.espressif.com/projects/esp-hardware-design-guidelines/en/latest/esp32s3/schematic-checklist.html#strapping-pins).
- **Button and camera.** The normally open button connects GPIO 14 to ground when pressed. The ESP32 provides the pull-up. The firmware assigns no GPIO to camera PWDN or RESET.

</details>

| Component | Function | ESP32-S3 GPIO |
| --- | --- | --- |
| OV2640 | VGA JPEG capture | XCLK 15, SDA 4, SCL 5, VSYNC 6, HREF 7, PCLK 13 |
| OV2640 | Data lines Y9 → Y2 | 16, 17, 18, 12, 10, 8, 9, 11 |
| VL53L0X and SSD1306 | Distance sensor and 128 × 64 OLED on shared I²C | SDA 1, SCL 2 |
| INMP441 | Microphone, I²S input | SCK 3, WS 45, SD 46 |
| MAX98357A | Speaker amplifier, I²S output | BCLK 41, LRC 42, DIN 21 |
| Push button | Hold to record, release to send | 14, internal pull-up |
| BC337 | Vibration motor driver | 47 |

### What changed between 29 s and 9 s?

| EC2 observation | AI | Wait before playback | Playback | Total |
| --- | ---: | ---: | ---: | ---: |
| Initial | 6 s | 6 s | 17 s | **29 s** |
| Intermediate | 3 s | 0 s | 11 s | **14 s** |
| Stable | 3 s | 1 s | 5 s | **9 s** |

In the last run, speech started after about **4 seconds** and finished after **9 seconds**. Shorter playback accounted for 12 of the 20 seconds saved. These are three individual requests, and the length of the answer affects the total.

**Recording.** The [firmware](firmware/CaneGuide_Main/CaneGuide_Main.ino) skips the first 200 ms of microphone warm-up, filters both input channels and selects the one with the higher RMS level. It stores the audio in PSRAM and sends a mono WAV.

**Playback.** The ESP32 checks the WAV header and streams audio in 2,048-byte chunks. It applies `0.35f` gain, clamps samples to the `int16` range and copies each sample to both I²S channels. The stereo buffer holds 4,096 bytes and output DMA uses 8 × 512 samples.

### Try it locally

From a fresh checkout, use Python 3.11 and PowerShell. The [R4 suite](tests/test_r4_backend.py) runs in mock mode without hardware or cloud credentials.

```powershell
python -m venv .venv
.\.venv\Scripts\Activate.ps1
python -m pip install -r requirements.txt
python -m pytest -q tests/test_r4_backend.py
```

**[8/8 tests passed](docs/TEST_AND_BENCHMARKS.md)** across six scenarios covering structured output, device authentication, duplicate requests, invalid images, WAV format and playback acknowledgement.

1. Copy [`.env.example`](.env.example) to `.env` if it does not exist. Set `DEVICE_API_TOKEN` locally and keep `MOCK_MODE=true` for the first run.
2. Run `python -m uvicorn app.main:app --host 127.0.0.1 --port 8000`. Open [the interactive API docs](http://127.0.0.1:8000/docs). Mock playback produces two tones over 1.5 seconds.
3. For a board test, bind Uvicorn to a private network interface reachable from the ESP32. Keep diagnostics and recorded media off the public internet. For live speech, configure OpenAI and AWS Polly locally and set `MOCK_MODE=false`.

### Run the board

1. In Arduino IDE, enable PSRAM for your ESP32-S3 and install Adafruit VL53L0X, Adafruit GFX and Adafruit SSD1306. Open [CaneGuide_Main.ino](firmware/CaneGuide_Main/CaneGuide_Main.ino).
2. Copy [`secrets.example.h`](firmware/CaneGuide_Main/secrets.example.h) to `secrets.h` in the same folder if needed. Set Wi-Fi, the server base URL and the matching device token locally. For XMC flash ID `0x207018`, verify bootloader compatibility with the board before flashing.
3. Open Serial Monitor at **115200 baud**. Send `t` for a three-second recording or hold the button for up to ten seconds. To test image upload with a fixed question, use the [camera test sketch](firmware/CaneGuide_Cam_Backend_Test) with its own local settings. It simulates the playback acknowledgement.

## Türkçe

**CaneGuide iki şekilde geri bildirim verir.** Yakında bir engel algıladığında bastonun sapı titrer. Daha fazla bilgi almak için düğmeye basılı tutup *“Kapı açık mı?”* gibi bir soru sorabilirsiniz. Düğmeyi bıraktığınızda cihaz ses kaydını ve kameradan aldığı tek bir kareyi sunucuya gönderir. Hoparlörden kısa bir Türkçe yanıt duyarsınız.

> [!WARNING]
> CaneGuide bir ders prototipidir. Gerçek dünyada tek başına navigasyon cihazı olarak kullanılmamalıdır. Dil modeli yalnızca çevreyi betimler. Titreşim motorunu yerel sensör görevi yönetir. Titreşim olmaması yolun açık olduğu anlamına gelmez.

### Wi-Fi kesildiğinde ne çalışır?

ESP32-S3, Wi-Fi bağlantısını kurmadan önce ayrı bir FreeRTOS görevi başlatır. Bu görev **100 ms** aralıklarla VL53L0X sensöründen mesafe ölçer. Bağlantı kesildiğinde, veri gönderilirken ve yanıt oynatılırken ölçüm sürer.

| Sensör ölçümü | Titreşim |
| --- | --- |
| 60 cm’nin altında | Motor 200 ms çalışır, 500 ms durur ve döngüyü tekrarlar |
| 60–70 cm arasında, sınırlar dahil | Sık açılıp kapanmayı önlemek için önceki durumu korur |
| 70 cm’nin üzerinde veya ölçüm geçersiz | Motor durur |

OLED ekranda mesafe, Wi-Fi bağlantısı ve cihazın durumu görünür. Sesli betimleme için sunucuya bağlantı gerekir.

### Sorudan sesli yanıta

```text
ESP32-S3 N16R8
  |-- VL53L0X --> yerel mesafe ölçümü --> BC337 --> titreşim motoru
  |-- SSD1306 <-- mesafe, bağlantı ve cihaz durumu
  |
  +-- INMP441 + OV2640 -- Wi-Fi (WAV + JPEG) --> AWS EC2 / FastAPI
                                                    |
                                     Whisper STT --> Vision LLM
                                                        |
                                                 Polly (Filiz)
                                                        |
     Hoparlör <-- MAX98357A <-- I2S <-- ESP32-S3 <-- Wi-Fi ile WAV
```

[Whisper ve görsel dil modeli](app/services/pipeline.py) için toplam 20 saniyelik süre sınırı vardır. Model, sorunun metnini ve fotoğrafı birlikte değerlendirir. Görüntü karanlıksa veya kadraj yetersizse `needs_new_frame` ve `clarification` alanlarıyla yeni bir kare isteyebilir. Polly, `answer_text` alanındaki yanıtı seslendirir.

| [Cihaz API’si](app/main.py) | İşlev |
| --- | --- |
| `POST /v1/query` | FastAPI, JPEG dosyasını, ses kaydını ve istek kimliğini kontrol eder. Başarılı yanıtta sorunun metni, yapılandırılmış sonuç ve ses bağlantısı yer alır. |
| `GET /v1/audio/{request_id}.wav` | Cihaz 16 kHz, 16 bit, mono PCM sesini parçalar hâlinde alır. |
| `POST /v1/status` | Cihaz aynı istek için `played` veya `failed` durumunu bildirir. |

[SQLite](app/database.py) sorguyu, işlem süresini ve oynatma durumunu kaydeder. FastAPI, WAV dosyalarını sunucunun yerel diskinden sunar. S3 ileride değerlendirilebilecek bir depolama seçeneğidir. Depoda ayrıca [App Runner yapılandırması](apprunner.yaml) bulunur.

### Donanım ve bağlantılar

**ESP32-S3 N16R8** kamera, mikrofon ve hoparlör için ayrı arayüzler kullanır. Mesafe sensörü ve OLED ekran aynı I²C hattını paylaşır. Şema [ana yazılımdaki pin eşlemesine](firmware/CaneGuide_Main/config.h) dayanır. GPIO numaraları kart üzerindeki fiziksel pin sırasını göstermez.

![ESP32-S3 ile kamera, mikrofon, amfi, ortak I²C hattı, düğme ve BC337 motor sürücüsünün bağlantılarını gösteren CaneGuide referans şeması](docs/wiring.svg)

[Vektörel şemayı tam boy aç](docs/wiring.svg) · Oklar sinyal yönünü, dolu noktalar elektriksel birleşimleri gösterir. Köprüyle kesişen hatlar birbirine bağlı değildir.

<details>
<summary><strong>Elektrik bağlantıları ve referans devre</strong></summary>

- **Besleme.** Şemada ESP32, modüller ve motor beslemesi için ortak toprak varsayılmıştır. Bağlantıdan önce her kartın besleme ve lojik seviyelerini kontrol edin. Güç dağıtımı ve bileşen değerleri fiziksel prototip üzerinde henüz doğrulanmadı.
- **Motor.** Kesikli çerçeve [örnek sürücü devresini](https://docs.arduino.cc/learn/electronics/transistor-motor-control/) gösterir. GPIO 47, [BC337](https://www.onsemi.com/pdf/datasheet/bc337-fsc-d.pdf) transistörünü baz direnci üzerinden sürer. Motora paralel koruma diyodunun katodu (K) beslemenin artı ucuna bağlanır.
- **Ses.** Hoparlörü [MAX98357A çıkışlarının](https://www.analog.com/media/en/technical-documentation/data-sheets/MAX98357A-MAX98357B.pdf#page=30) arasına bağlayın. Hoparlörün iki ucu da topraktan ayrı kalır. Mikrofonun kullandığı GPIO 3, 45 ve 46, [ESP32-S3 açılırken okunan pinlerdir](https://docs.espressif.com/projects/esp-hardware-design-guidelines/en/latest/esp32s3/schematic-checklist.html#strapping-pins). Sıfırlama sırasında bu pinlerin seviyelerini kontrol edin.
- **Düğme ve kamera.** Normalde açık olan düğme, basıldığında GPIO 14’ü toprağa bağlar. ESP32’nin dahili pull-up direnci kullanılır. Yazılımda kameranın PWDN ve RESET uçlarına GPIO atanmamıştır.

</details>

| Bileşen | Görevi | ESP32-S3 GPIO |
| --- | --- | --- |
| OV2640 | VGA çözünürlükte JPEG çekimi | XCLK 15, SDA 4, SCL 5, VSYNC 6, HREF 7, PCLK 13 |
| OV2640 | Y9 → Y2 veri hatları | 16, 17, 18, 12, 10, 8, 9, 11 |
| VL53L0X ve SSD1306 | Ortak I²C hattında mesafe sensörü ve 128 × 64 OLED | SDA 1, SCL 2 |
| INMP441 | Mikrofon, I²S girişi | SCK 3, WS 45, SD 46 |
| MAX98357A | Hoparlör amfisi, I²S çıkışı | BCLK 41, LRC 42, DIN 21 |
| Düğme | Basılı tutarak kaydetme, bırakınca gönderme | 14, dahili pull-up |
| BC337 | Titreşim motoru sürücüsü | 47 |

### Süre 29 saniyeden 9 saniyeye nasıl indi?

| EC2 ölçümü | Yapay zekâ | Oynatma öncesi bekleme | Oynatma | Toplam |
| --- | ---: | ---: | ---: | ---: |
| İlk sürüm | 6 sn | 6 sn | 17 sn | **29 sn** |
| Ara sürüm | 3 sn | 0 sn | 11 sn | **14 sn** |
| Kararlı sürüm | 3 sn | 1 sn | 5 sn | **9 sn** |

Son ölçümde ses yaklaşık **4. saniyede başladı** ve **9. saniyede bitti**. Toplam 20 saniyelik kazanımın 12 saniyesi, oynatma süresinin kısalmasından geldi. Tablo üç ayrı isteği gösterir. Yanıtın uzunluğu toplam süreyi etkiler.

**Kayıt.** [Firmware](firmware/CaneGuide_Main/CaneGuide_Main.ino), mikrofonun ilk 200 ms’lik ısınma süresini atlar. İki giriş kanalını filtreler ve RMS seviyesi daha yüksek olan kanalı seçer. Sesi PSRAM’de tutar ve mono WAV olarak gönderir.

**Oynatma.** ESP32, WAV başlığını doğrular ve sesi 2048 baytlık parçalar hâlinde okur. Her örneğe `0.35f` kazanç uygular, değeri `int16` aralığında tutar ve iki I²S kanalına kopyalar. Stereo çıkış tamponu 4096 bayttır. Çıkış için 512 örneklik 8 DMA tamponu kullanılır.

### Bilgisayarda deneme

Projeyi indirdikten sonra kök klasörde Python 3.11 ve PowerShell ile aşağıdaki komutları çalıştırın. [R4 kabul testleri](tests/test_r4_backend.py) donanım ve bulut hesabı gerektirmeden mock modunda çalışır.

```powershell
python -m venv .venv
.\.venv\Scripts\Activate.ps1
python -m pip install -r requirements.txt
python -m pytest -q tests/test_r4_backend.py
```

**[8 testin 8’i geçti.](docs/TEST_AND_BENCHMARKS.md)** Altı senaryo, JSON yanıtını, cihaz kimlik doğrulamasını, yinelenen istekleri, geçersiz görselleri, WAV biçimini ve oynatma bildirimini kapsar.

1. `.env` henüz yoksa [`.env.example`](.env.example) dosyasını bu adla kopyalayın. `DEVICE_API_TOKEN` değerini yerel dosyada belirleyin. İlk denemede `MOCK_MODE=true` ayarını koruyun.
2. `python -m uvicorn app.main:app --host 127.0.0.1 --port 8000` ile sunucuyu başlatıp [etkileşimli API belgesini](http://127.0.0.1:8000/docs) açın. Deneme modunda 1,5 saniye süren iki ton duyulur.
3. Kartla denemek için Uvicorn’u ESP32’nin erişebildiği özel ağ adresinde çalıştırın. Tanılama ekranını ve medya kayıtlarını internete açmayın. Gerçek sesli yanıtlar için OpenAI ve AWS Polly ayarlarını yerel olarak tamamlayıp `MOCK_MODE=false` seçin.

### Kartı çalıştırma

1. Arduino IDE’de ESP32-S3 için PSRAM’i etkinleştirin. Adafruit VL53L0X, Adafruit GFX ve Adafruit SSD1306 kütüphanelerini kurup [CaneGuide_Main.ino](firmware/CaneGuide_Main/CaneGuide_Main.ino) dosyasını açın.
2. `secrets.h` yoksa aynı klasördeki [`secrets.example.h`](firmware/CaneGuide_Main/secrets.example.h) dosyasını bu adla kopyalayın. Wi-Fi bilgilerini ve sunucunun temel adresini yerel kopyaya girin. `DEVICE_TOKEN` değeri sunucudaki `DEVICE_API_TOKEN` ile eşleşmelidir. XMC flash kimliği `0x207018` ise yüklemeden önce bootloader’ın kartla uyumunu doğrulayın.
3. Seri Monitör’ü **115200 baud** hızında açın. Üç saniyelik kayıt için `t` gönderin veya düğmeye en fazla on saniye basılı tutun. Sabit bir soruyla görüntü gönderimini sınamak için [kamera test yazılımını](firmware/CaneGuide_Cam_Backend_Test) kendi yerel ayarlarıyla kullanın. Bu testte oynatma bildirimi simüle edilir.

[English](#english) | [Türkçe](#türkçe)　·　[Testler ve ölçümler](docs/TEST_AND_BENCHMARKS.md)
