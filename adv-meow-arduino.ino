// Meow — M5Stack Cardputer (Arduino / M5Cardputer)
// Translated from UIFlow 2.x MicroPython source.
//
// Libraries required (install via Arduino Library Manager):
//   M5Cardputer  https://github.com/m5stack/M5Cardputer
//
// Board: "M5Stack-Cardputer" (esp32 board package by Espressif)
//
// SD card wiring (matches original): SCK=40, MISO=39, MOSI=14, CS=12
// WAV and MP3 files in SOUNDS_DIR on the SD card.
//
// Key assignment rules:
//   Phase 1 — single-letter filenames (a.wav, a.mp3, a-name.wav, …) map to
//             their key. Priority: lowercase-wav > lowercase-mp3 > uppercase-wav
//             > uppercase-mp3. Losers fall through to phase 2.
//   Phase 2 — remaining files (wav and mp3) sorted alphabetically, cycled
//             across the unassigned letter keys.
//
// Playback controls:
//   Any letter key — play that key's sound (interrupts current playback).
//   Space / any other key — stop playback immediately.

// Defined before includes so Arduino's proto-generator sees them first.
struct WavInfo {
  uint32_t sampleRate;
  bool     stereo;
  uint8_t  bitsPerSample;
  uint32_t dataSize;
};

#include <M5Cardputer.h>
#include <SD.h>
#include <SPI.h>
#include <vector>
#include <algorithm>
#define MINIMP3_IMPLEMENTATION
#include "minimp3.h"
#include "sound_a.h"
#include "sound_b.h"
#include "sound_c.h"
#include "sound_d.h"
#include "sound_e.h"

// Defined here so Arduino's auto-generated prototypes see it before use.
struct SoundEntry {
  String         sdPath;
  const uint8_t* embData   = nullptr;
  size_t         embLen    = 0;
  bool           isDefault = false;  // true = embedded default; Phase 2 must not overwrite
};

// ---------------------------------------------------------------------------
// Display correction — pixels are ~15% wider than tall on the 1.14" panel.
// Adjust PAR until circles look round; decrease if still tall, increase if wide.
// ---------------------------------------------------------------------------
static const float PAR = 0.90f;                    // pixel aspect ratio correction
static inline int32_t ry(int32_t rx) { return (int32_t)(rx * PAR + 0.5f); }

// ---------------------------------------------------------------------------
// SD card pins
// ---------------------------------------------------------------------------
#define SD_SCK  40
#define SD_MISO 39
#define SD_MOSI 14
#define SD_CS   12

static SPIClass    sdSPI(HSPI);
static bool        sdOk       = false;
static const char* SOUNDS_DIR = "/meow sounds";
static String      activeSoundsDir;

// ---------------------------------------------------------------------------
// Battery / volume state
// ---------------------------------------------------------------------------
static float         battAccum = 0.0f;
static int           lastBatt  = 0;
static unsigned long lastTick  = 0;
static int           volumePct = 50;   // 0–100, step 5

// ---------------------------------------------------------------------------
// Key map  (index 0 = 'a' … 25 = 'z',  empty String = no file assigned)
// ---------------------------------------------------------------------------
static SoundEntry keyMap[26];

// Returns true if filename matches "X.wav" or "X-anything.wav" for the given
// lowercase letter — i.e. a single leading letter (either case) is the key.
static bool isAudioFile(const String& nameLower) {
  return nameLower.endsWith(".wav") || nameLower.endsWith(".mp3");
}

static bool isLetterFile(const String& name, char lc) {
  if (name.length() < 5) return false;
  if (tolower((unsigned char)name[0]) != lc) return false;
  String sl = name.substring(1);
  sl.toLowerCase();
  if (sl == ".wav" || sl == ".mp3") return true;
  if (sl.length() >= 5 && sl[0] == '-' && isAudioFile(sl.substring(1))) return true;
  return false;
}

static void buildKeyMap(bool includeBuiltins = true) {
  for (int i = 0; i < 26; i++) {
    keyMap[i].sdPath   = "";
    keyMap[i].embData  = nullptr;
    keyMap[i].embLen   = 0;
    keyMap[i].isDefault = false;
  }

  if (includeBuiltins) {
    keyMap[0].embData  = embedded_a_wav;  keyMap[0].embLen = embedded_a_wav_len;  keyMap[0].isDefault = true;
    keyMap[1].embData  = embedded_b_wav;  keyMap[1].embLen = embedded_b_wav_len;  keyMap[1].isDefault = true;
    keyMap[2].embData  = embedded_c_wav;  keyMap[2].embLen = embedded_c_wav_len;  keyMap[2].isDefault = true;
    keyMap[3].embData  = embedded_d_wav;  keyMap[3].embLen = embedded_d_wav_len;  keyMap[3].isDefault = true;
    keyMap[4].embData  = embedded_e_wav;  keyMap[4].embLen = embedded_e_wav_len;  keyMap[4].isDefault = true;
  }

  if (!sdOk) return;

  // Collect every .wav filename from activeSoundsDir
  File dir = SD.open(activeSoundsDir.c_str());
  if (!dir || !dir.isDirectory()) {
    Serial.printf("Cannot open %s\n", activeSoundsDir.c_str());
    return;
  }

  std::vector<String> allFiles;
  for (File f = dir.openNextFile(); f; f = dir.openNextFile()) {
    if (!f.isDirectory()) {
      String name = String(f.name());
      // entry.name() may include a leading path on some SD lib versions
      int slash = name.lastIndexOf('/');
      if (slash >= 0) name = name.substring(slash + 1);

      String lower = name;
      lower.toLowerCase();
      if (isAudioFile(lower)) allFiles.push_back(name);
    }
  }
  dir.close();

  int n = (int)allFiles.size();
  std::vector<bool> consumed(n, false);

  // ------------------------------------------------------------------
  // Phase 1 — assign single-letter files to their key.
  // Priority: lowercase-wav > lowercase-mp3 > uppercase-wav > uppercase-mp3.
  // When both .wav and .mp3 match the same key, wav wins and mp3 falls
  // through to phase 2 unconsumed.
  // ------------------------------------------------------------------
  for (int k = 0; k < 26; k++) {
    char lc = 'a' + k;

    int lcWav = -1, lcMp3 = -1, ucWav = -1, ucMp3 = -1;
    for (int i = 0; i < n; i++) {
      if (consumed[i]) continue;
      if (!isLetterFile(allFiles[i], lc)) continue;
      String lower = allFiles[i]; lower.toLowerCase();
      bool isLc  = islower((unsigned char)allFiles[i][0]);
      bool isMp3 = lower.endsWith(".mp3");
      if      (isLc && !isMp3) lcWav = i;
      else if (isLc &&  isMp3) lcMp3 = i;
      else if (!isLc && !isMp3) ucWav = i;
      else                      ucMp3 = i;
    }

    int winner = (lcWav >= 0) ? lcWav :
                 (lcMp3 >= 0) ? lcMp3 :
                 (ucWav >= 0) ? ucWav :
                 (ucMp3 >= 0) ? ucMp3 : -1;

    if (winner >= 0) {
      keyMap[k].sdPath = activeSoundsDir + "/" + allFiles[winner];
      keyMap[k].embData  = nullptr;
      keyMap[k].isDefault = false;
      consumed[winner] = true;
    }
  }

  // ------------------------------------------------------------------
  // Phase 2 — remaining files sorted alphabetically, cycled across the
  //           keys that were not claimed in phase 1.
  // ------------------------------------------------------------------
  std::vector<String> remaining;
  for (int i = 0; i < n; i++)
    if (!consumed[i]) remaining.push_back(allFiles[i]);

  std::sort(remaining.begin(), remaining.end());

  if (remaining.empty()) return;

  int ri = 0;
  for (int k = 0; k < 26; k++) {
    if (keyMap[k].sdPath.isEmpty() && !keyMap[k].isDefault) {
      keyMap[k].sdPath = activeSoundsDir + "/" +remaining[ri % (int)remaining.size()];  keyMap[k].embData = nullptr;
      ri++;
    }
  }

  // Debug: print the map to Serial
  for (int k = 0; k < 26; k++) {
    if (!keyMap[k].sdPath.isEmpty())
      Serial.printf("  %c -> %s\n", 'a' + k, keyMap[k].sdPath.c_str());
    else if (keyMap[k].embData)
      Serial.printf("  %c -> [built-in]\n", 'a' + k);
  }
}

// ---------------------------------------------------------------------------
// Cat face drawing
// ---------------------------------------------------------------------------

// Tilted ellipse via vertical scan lines. tilt = y-shift per x-pixel (positive = right side lower).
static void fillTiltedEllipse(int cx, int cy, int rx, int ry, float tilt, uint32_t color) {
  for (int x = -rx; x <= rx; x++) {
    float t   = (float)x / rx;
    int halfH = (int)(ry * sqrtf(1.0f - t * t) + 0.5f);
    int dy    = (int)(tilt * x + 0.5f);
    M5Cardputer.Display.fillRect(cx + x, cy + dy - halfH, 1, halfH * 2 + 1, color);
  }
}

static const float MOUTH_TILT = 1.0f / 12;  // right edge 1px lower than center

static void showMouth() {
  fillTiltedEllipse(115, 80, 13, 7, MOUTH_TILT, (uint32_t)0x000000);  // border
  fillTiltedEllipse(115, 80, 12, 6, MOUTH_TILT, (uint32_t)0x990000);  // fill
}

static void clearMouth() {
  // Erase mouth area, then draw a thin closed-mouth line between ellipse endpoints
  M5Cardputer.Display.fillRect(102, 72, 27, 17, WHITE);
  M5Cardputer.Display.drawLine(103, 79, 127, 81, (uint32_t)0x000000);
  M5Cardputer.Display.drawLine(103, 80, 127, 82, (uint32_t)0x000000);
}

static void drawCat() {
  M5Cardputer.Display.fillScreen(BLACK);

  // Face
  M5Cardputer.Display.fillEllipse(119, 66, 37, ry(37), WHITE);

  // Ears
  M5Cardputer.Display.fillTriangle( 92, 22,  92, 47, 125, 47, WHITE);
  M5Cardputer.Display.fillTriangle(150, 22, 122, 43, 149, 52, WHITE);

  // Left eye (purple)
  M5Cardputer.Display.fillEllipse(104, 59, 6, ry(6), (uint32_t)0x6312E3);
  M5Cardputer.Display.drawEllipse(104, 59, 6, ry(6), WHITE);

  // Right eye (blue-purple)
  M5Cardputer.Display.fillEllipse(129, 62, 6, ry(6), (uint32_t)0x5C1AF8);
  M5Cardputer.Display.drawEllipse(129, 62, 6, ry(6), WHITE);

  // Left whiskers
  M5Cardputer.Display.drawLine( 39, 70,  86, 70, WHITE);
  M5Cardputer.Display.drawLine( 42, 83,  92, 75, WHITE);
  M5Cardputer.Display.drawLine( 40, 55,  85, 64, WHITE);

  // Right whiskers
  M5Cardputer.Display.drawLine(156, 67, 195, 68, WHITE);
  M5Cardputer.Display.drawLine(147, 73, 196, 82, WHITE);
  M5Cardputer.Display.drawLine(141, 63, 190, 53, WHITE);

  clearMouth();
}

// ---------------------------------------------------------------------------
// Battery display
// ---------------------------------------------------------------------------

static void drawBattery() {
  M5Cardputer.Display.fillRect(140, 0, 95, 14, BLACK);
  M5Cardputer.Display.setTextColor(WHITE, BLACK);
  M5Cardputer.Display.setTextSize(1.5);
  M5Cardputer.Display.setTextDatum(MR_DATUM);
  M5Cardputer.Display.drawString(String("Batt: ") + lastBatt + "%", 235, 7);
}

static void applyVolume() {
  M5Cardputer.Speaker.setVolume(volumePct * 255 / 100);
}

static void drawVolume() {
  M5Cardputer.Display.fillRect(0, 0, 110, 14, BLACK);
  M5Cardputer.Display.setTextColor(WHITE, BLACK);
  M5Cardputer.Display.setTextSize(1.5);
  M5Cardputer.Display.setTextDatum(ML_DATUM);
  M5Cardputer.Display.drawString(String("Vol: ") + volumePct + "%", 5, 7);
}

static void changeVolume(int delta) {
  volumePct = constrain(volumePct + delta, 0, 100);
  applyVolume();
  drawVolume();
}

// Returns true if c was a volume key (caller should not treat it as a sound key).
// +/= or ; raise volume; -/_ or . lower it.
static bool handleVolumeKey(char c, bool fn) {
  if (c == '+' || c == '=' || c == ';') { changeVolume(5);  return true; }
  if (c == '-' || c == '_' || c == '.') { changeVolume(-5); return true; }
  return false;
}

static void drawFilename(const String& path) {
  int slash = path.lastIndexOf('/');
  String name = (slash >= 0) ? path.substring(slash + 1) : path;
  M5Cardputer.Display.fillRect(0, 120, 240, 15, BLACK);
  M5Cardputer.Display.setTextColor(WHITE, BLACK);
  M5Cardputer.Display.setTextSize(1.5);
  M5Cardputer.Display.setTextDatum(ML_DATUM);
  M5Cardputer.Display.drawString(name, 5, 127);
}

static void drawProgress(float frac) {
  static int maxDashes = 0;
  M5Cardputer.Display.setFont(&fonts::DejaVu9);
  M5Cardputer.Display.setTextSize(1);
  if (maxDashes == 0)
    maxDashes = max(1, (int)((236) / M5Cardputer.Display.textWidth("-")));
  int n = (int)(frac * maxDashes + 0.5f);
  if (n < 0) n = 0;
  if (n > maxDashes) n = maxDashes;
  String bar = "";
  bar.reserve(n);
  for (int i = 0; i < n; i++) bar += '-';
  M5Cardputer.Display.fillRect(0, 111, 240, 9, BLACK);
  if (n > 0) {
    M5Cardputer.Display.setTextColor(WHITE, BLACK);
    M5Cardputer.Display.setCursor(2, 111);
    M5Cardputer.Display.print(bar);
  }
}

static void clearProgress() {
  M5Cardputer.Display.fillRect(0, 111, 240, 9, BLACK);
}

// ---------------------------------------------------------------------------
// Audio — streaming from SD card via ping-pong double buffer.
//
// Chunk A starts playing while chunk B is read from SD.  When A finishes,
// B starts immediately (gap ≈ µs), then chunk C is read while B plays, etc.
// Files of any size are supported; only two 32 KB buffers are held in RAM.
//
// Returns the key that stopped playback:
//   'a'–'z'  — a letter key was pressed (caller should play that sound next)
//   ' '      — space or any non-letter key was pressed (just stop)
//   0        — file finished naturally
// ---------------------------------------------------------------------------

static bool parseWavHeaderFromBuffer(const uint8_t* data, size_t len, WavInfo& out, size_t& audioOffset) {
  if (len < 12) return false;
  if (memcmp(data, "RIFF", 4) || memcmp(data + 8, "WAVE", 4)) return false;

  size_t pos = 12;
  bool hasFmt = false;

  while (pos + 8 <= len) {
    uint32_t sz = (uint32_t)data[pos+4]        | ((uint32_t)data[pos+5] << 8)
                | ((uint32_t)data[pos+6] << 16) | ((uint32_t)data[pos+7] << 24);

    if (!memcmp(data + pos, "fmt ", 4)) {
      if (pos + 8 + sz > len) return false;
      const uint8_t* fmt = data + pos + 8;
      if ((fmt[0] | (fmt[1] << 8)) != 1) return false;
      out.stereo     = ((fmt[2] | (fmt[3] << 8)) == 2);
      out.sampleRate = (uint32_t)fmt[4]        | ((uint32_t)fmt[5] << 8)
                     | ((uint32_t)fmt[6] << 16) | ((uint32_t)fmt[7] << 24);
      out.bitsPerSample = (uint8_t)(fmt[14] | (fmt[15] << 8));
      if (out.bitsPerSample != 8 && out.bitsPerSample != 16 &&
          out.bitsPerSample != 24 && out.bitsPerSample != 32) return false;
      hasFmt = true;
      pos += 8 + sz + (sz & 1);
    } else if (!memcmp(data + pos, "data", 4)) {
      if (!hasFmt) return false;
      out.dataSize = sz;
      audioOffset  = pos + 8;
      return true;
    } else {
      pos += 8 + sz + (sz & 1);
    }
  }
  return false;
}

static const size_t STREAM_CHUNK = 32 * 1024;

// Convert 24- or 32-bit PCM in-place to 16-bit (takes upper 2 bytes of each sample).
// Safe to call in-place because output is always <= input size.
// Returns number of int16_t samples produced.
static size_t convertTo16(uint8_t* buf, size_t byteCount, uint8_t bitsPerSample) {
  int16_t* out = (int16_t*)buf;
  if (bitsPerSample == 24) {
    size_t n = byteCount / 3;
    for (size_t i = 0; i < n; i++)
      out[i] = (int16_t)(buf[i * 3 + 1] | ((int8_t)buf[i * 3 + 2] << 8));
    return n;
  } else {  // 32-bit
    size_t n = byteCount / 4;
    for (size_t i = 0; i < n; i++)
      out[i] = (int16_t)(buf[i * 4 + 2] | ((int8_t)buf[i * 4 + 3] << 8));
    return n;
  }
}

// Plays an embedded (flash-resident) WAV, copying chunks to DRAM for the speaker DMA.
// Returns same values as streamWav().
static char playEmbeddedWav(const uint8_t* data, size_t len) {
  WavInfo info = {};
  size_t  audioOffset = 0;
  if (!parseWavHeaderFromBuffer(data, len, info, audioOffset)) {
    Serial.println("Bad embedded WAV header");
    return 0;
  }

  const uint8_t* audio    = data + audioOffset;
  size_t         audioLen = min((size_t)info.dataSize, len - audioOffset);

  uint8_t* buf = (uint8_t*)malloc(STREAM_CHUNK);
  if (!buf) { Serial.println("malloc failed for embedded buffer"); return 0; }

  size_t bytesPerFrame = (info.bitsPerSample / 8) * (info.stereo ? 2 : 1);
  size_t readSize      = STREAM_CHUNK - (STREAM_CHUNK % bytesPerFrame);

  M5Cardputer.Speaker.stop();
  char   interrupted = 0;
  size_t offset      = 0;

  while (offset < audioLen && !interrupted) {
    size_t chunkSize = min(readSize, audioLen - offset);
    drawProgress(audioLen > 0 ? (float)offset / audioLen : 0.0f);
    memcpy(buf, audio + offset, chunkSize);
    offset += chunkSize;

    if (info.bitsPerSample == 8) {
      M5Cardputer.Speaker.playRaw((int8_t*)buf, chunkSize,
                                  info.sampleRate, info.stereo, 1, 0, false);
    } else {
      size_t samples = (info.bitsPerSample == 16) ? chunkSize / 2
                                                   : convertTo16(buf, chunkSize, info.bitsPerSample);
      M5Cardputer.Speaker.playRaw((int16_t*)buf, samples,
                                  info.sampleRate, info.stereo, 1, 0, false);
    }

    while (M5Cardputer.Speaker.isPlaying()) {
      M5Cardputer.update();
      if (M5Cardputer.Keyboard.isChange() && M5Cardputer.Keyboard.isPressed()) {
        Keyboard_Class::KeysState ks = M5Cardputer.Keyboard.keysState();
        if (ks.enter) { interrupted = '\r'; break; }
        for (char c : ks.word) {
          if (handleVolumeKey(c, ks.fn)) continue;
          interrupted = (c >= 'a' && c <= 'z') ? (char)c : ' ';
          break;
        }
        if (interrupted) break;
      }
      delay(1);
    }
    if (interrupted) M5Cardputer.Speaker.stop();
  }

  free(buf);
  return interrupted;
}

static bool parseWavHeader(File& f, WavInfo& out) {
  uint8_t riff[12];
  if (f.read(riff, 12) != 12) return false;
  if (memcmp(riff, "RIFF", 4) || memcmp(riff + 8, "WAVE", 4)) return false;

  bool hasFmt = false;
  uint8_t chunk[8];

  while (f.read(chunk, 8) == 8) {
    uint32_t sz = (uint32_t)chunk[4]        | ((uint32_t)chunk[5] << 8)
                | ((uint32_t)chunk[6] << 16) | ((uint32_t)chunk[7] << 24);

    if (!memcmp(chunk, "fmt ", 4)) {
      uint8_t fmt[40] = {};
      uint32_t rSz = min(sz, (uint32_t)sizeof(fmt));
      if (f.read(fmt, rSz) != rSz) return false;
      if (sz > rSz)  f.seek(f.position() + (sz - rSz));
      if (sz & 1)    f.seek(f.position() + 1);

      if ((fmt[0] | (fmt[1] << 8)) != 1) return false;  // non-PCM not supported
      out.stereo     = ((fmt[2] | (fmt[3] << 8)) == 2);
      out.sampleRate = (uint32_t)fmt[4]        | ((uint32_t)fmt[5] << 8)
                     | ((uint32_t)fmt[6] << 16) | ((uint32_t)fmt[7] << 24);
      out.bitsPerSample = (uint8_t)(fmt[14] | (fmt[15] << 8));
      if (out.bitsPerSample != 8 && out.bitsPerSample != 16 &&
          out.bitsPerSample != 24 && out.bitsPerSample != 32) return false;
      hasFmt = true;

    } else if (!memcmp(chunk, "data", 4)) {
      if (!hasFmt) return false;
      out.dataSize = sz;
      return true;   // file position is now at the first byte of audio data

    } else {
      f.seek(f.position() + sz + (sz & 1));  // skip unknown chunk (word-aligned)
    }
  }
  return false;
}

static char streamWav(const String& path) {
  if (!sdOk) return 0;

  File f = SD.open(path.c_str());
  if (!f) { Serial.printf("File not found: %s\n", path.c_str()); return 0; }

  WavInfo info = {};
  if (!parseWavHeader(f, info)) {
    Serial.println("Bad WAV header");
    f.close();
    return 0;
  }

  uint8_t* buf[2] = { (uint8_t*)malloc(STREAM_CHUNK), (uint8_t*)malloc(STREAM_CHUNK) };
  if (!buf[0] || !buf[1]) {
    free(buf[0]); free(buf[1]);
    Serial.println("malloc failed for stream buffers");
    f.close();
    return 0;
  }

  M5Cardputer.Speaker.stop();

  char   interrupted   = 0;
  size_t remaining     = info.dataSize;
  size_t playedBytes   = 0;
  int    cur           = 0;
  size_t bytesPerFrame = (info.bitsPerSample / 8) * (info.stereo ? 2 : 1);
  size_t readSize      = STREAM_CHUNK - (STREAM_CHUNK % bytesPerFrame);

  // Prime: read first chunk before entering the loop
  size_t curSize = f.read(buf[cur], min(readSize, remaining));
  remaining -= curSize;

  while (curSize > 0) {
    drawProgress(info.dataSize > 0 ? (float)playedBytes / info.dataSize : 0.0f);

    // Start playing the current chunk
    if (info.bitsPerSample == 8) {
      M5Cardputer.Speaker.playRaw((int8_t*)buf[cur], curSize,
                                  info.sampleRate, info.stereo, 1, 0, false);
    } else {
      size_t samples = (info.bitsPerSample == 16) ? curSize / 2
                                                   : convertTo16(buf[cur], curSize, info.bitsPerSample);
      M5Cardputer.Speaker.playRaw((int16_t*)buf[cur], samples,
                                  info.sampleRate, info.stereo, 1, 0, false);
    }

    // While it plays, pre-fill the other buffer from SD
    int nxt = 1 - cur;
    size_t nxtSize = (remaining > 0) ? f.read(buf[nxt], min(readSize, remaining)) : 0;
    if (nxtSize) remaining -= nxtSize;

    // Poll keyboard until this chunk finishes
    while (M5Cardputer.Speaker.isPlaying()) {
      M5Cardputer.update();
      if (M5Cardputer.Keyboard.isChange() && M5Cardputer.Keyboard.isPressed()) {
        Keyboard_Class::KeysState ks = M5Cardputer.Keyboard.keysState();
        if (ks.enter) { interrupted = '\r'; break; }
        for (char c : ks.word) {
          if (handleVolumeKey(c, ks.fn)) continue;
          interrupted = (c >= 'a' && c <= 'z') ? (char)c : ' ';
          break;
        }
        if (interrupted) break;
      }
      delay(1);
    }

    if (interrupted) { M5Cardputer.Speaker.stop(); break; }

    // Swap buffers — next chunk is ready, gap is only loop overhead (~µs)
    playedBytes += curSize;
    cur = nxt;
    curSize = nxtSize;
  }

  free(buf[0]);
  free(buf[1]);
  f.close();
  return interrupted;
}

// ---------------------------------------------------------------------------
// Audio — streaming MP3 from SD card via minimp3 frame-by-frame decode.
// Returns same values as streamWav().
// ---------------------------------------------------------------------------

static const size_t MP3_IN_BUF = 8 * 1024;

static char streamMp3(const String& path) {
  if (!sdOk) return 0;

  File f = SD.open(path.c_str());
  if (!f) { Serial.printf("File not found: %s\n", path.c_str()); return 0; }

  uint32_t fileSize = f.size();

  uint8_t*  inBuf  = (uint8_t*)malloc(MP3_IN_BUF);
  int16_t*  pcmBuf = (int16_t*)malloc(MINIMP3_MAX_SAMPLES_PER_FRAME * sizeof(int16_t));
  mp3dec_t* dec    = (mp3dec_t*)malloc(sizeof(mp3dec_t));
  if (!inBuf || !pcmBuf || !dec) {
    free(inBuf); free(pcmBuf); free(dec);
    Serial.println("malloc failed for MP3 buffers");
    f.close();
    return 0;
  }

  mp3dec_init(dec);

  char   interrupted    = 0;
  size_t inFill         = 0;
  size_t bytesConsumed  = 0;

  inFill = f.read(inBuf, MP3_IN_BUF);

  M5Cardputer.Speaker.stop();

  while (inFill > 0 && !interrupted) {
    mp3dec_frame_info_t info;
    int samples = mp3dec_decode_frame(dec, inBuf, (int)inFill, pcmBuf, &info);

    if (info.frame_bytes == 0) break;  // no sync found

    // Consume frame_bytes and slide buffer
    size_t rem = inFill - info.frame_bytes;
    if (rem > 0) memmove(inBuf, inBuf + info.frame_bytes, rem);
    inFill = rem;
    bytesConsumed += info.frame_bytes;

    // Refill from file
    size_t nRead = f.read(inBuf + inFill, MP3_IN_BUF - inFill);
    inFill += nRead;

    if (samples > 0) {
      drawProgress(fileSize > 0 ? (float)bytesConsumed / fileSize : 0.0f);

      bool stereo      = (info.channels == 2);
      int  totalSamples = samples * info.channels;

      M5Cardputer.Speaker.playRaw(pcmBuf, totalSamples, info.hz, stereo, 1, 0, false);

      while (M5Cardputer.Speaker.isPlaying()) {
        M5Cardputer.update();
        if (M5Cardputer.Keyboard.isChange() && M5Cardputer.Keyboard.isPressed()) {
          Keyboard_Class::KeysState ks = M5Cardputer.Keyboard.keysState();
          if (ks.enter) { interrupted = '\r'; break; }
          for (char c : ks.word) {
            if (handleVolumeKey(c, ks.fn)) continue;
            interrupted = (c >= 'a' && c <= 'z') ? (char)c : ' ';
            break;
          }
          if (interrupted) break;
        }
        delay(1);
      }

      if (interrupted) M5Cardputer.Speaker.stop();
    }
  }

  free(inBuf);
  free(pcmBuf);
  free(dec);
  f.close();
  return interrupted;
}

// ---------------------------------------------------------------------------
// Folder picker — invoked on Enter key
// ---------------------------------------------------------------------------

static void pickFolder() {
  String rootName = String(SOUNDS_DIR);
  int sl = rootName.lastIndexOf('/');
  rootName = rootName.substring(sl + 1);

  std::vector<String> folders;
  bool inSubfolder = (activeSoundsDir != String(SOUNDS_DIR));
  if (inSubfolder) folders.push_back(rootName);

  File dir = SD.open(SOUNDS_DIR);
  if (dir && dir.isDirectory()) {
    for (File f = dir.openNextFile(); f; f = dir.openNextFile()) {
      if (f.isDirectory()) {
        String name = String(f.name());
        int slash = name.lastIndexOf('/');
        if (slash >= 0) name = name.substring(slash + 1);
        folders.push_back(name);
      }
    }
    dir.close();
  }

  if (folders.empty()) return;

  int sortStart = inSubfolder ? 1 : 0;
  std::sort(folders.begin() + sortStart, folders.end());

  int n         = (int)folders.size();
  int selected  = 0;
  int scrollOff = 0;

  const int BX = 5, BY = 5, BW = 230, BH = 125;
  const int IH = 22;    // item row height (DejaVu18 + padding)
  const int MV = (BH - 3) / IH;  // 3 = 1px top border + 1px pad + 1px bottom border

  auto draw = [&]() {
    M5Cardputer.Display.fillRect(BX, BY, BW, BH, 0x0821);
    M5Cardputer.Display.drawRect(BX, BY, BW, BH, TFT_WHITE);
    M5Cardputer.Display.setFont(&fonts::DejaVu18);
    M5Cardputer.Display.setTextSize(1);
    M5Cardputer.Display.setTextDatum(ML_DATUM);
    for (int i = 0; i < MV && scrollOff + i < n; i++) {
      int idx = scrollOff + i;
      int iy  = BY + 1 + i * IH;
      bool sel = (idx == selected);
      M5Cardputer.Display.fillRect(BX + 2, iy, BW - 4, IH, sel ? TFT_WHITE : 0x0821);
      M5Cardputer.Display.setTextColor(sel ? TFT_BLACK : TFT_WHITE);
      M5Cardputer.Display.drawString(folders[idx], BX + 8, iy + IH / 2);
    }
  };

  draw();

  while (true) {
    M5Cardputer.update();
    if (!M5Cardputer.Keyboard.isChange() || !M5Cardputer.Keyboard.isPressed()) {
      delay(10);
      continue;
    }
    Keyboard_Class::KeysState ks = M5Cardputer.Keyboard.keysState();

    auto restoreScreen = [&]() {
      M5Cardputer.Display.setFont(&fonts::DejaVu9);
      M5Cardputer.Display.setTextSize(1);
      M5Cardputer.Display.setTextDatum(TL_DATUM);
      drawCat();
      drawBattery();
      drawVolume();
    };

    if (ks.enter) {
      activeSoundsDir = (inSubfolder && selected == 0)
                        ? String(SOUNDS_DIR)
                        : String(SOUNDS_DIR) + "/" + folders[selected];
      buildKeyMap(false);
      restoreScreen();
      return;
    }

    if (ks.del) {
      restoreScreen();
      return;
    }

    bool changed = false;
    for (char c : ks.word) {
      if (c == ';' && selected > 0)      { selected--; changed = true; }
      if (c == '.' && selected < n - 1)  { selected++; changed = true; }
    }
    if (changed) {
      if (selected < scrollOff) scrollOff = selected;
      if (selected >= scrollOff + MV) scrollOff = selected - MV + 1;
      draw();
    }
  }
}

// ---------------------------------------------------------------------------
// Arduino entry points
// ---------------------------------------------------------------------------

void setup() {
  auto cfg = M5.config();
  M5Cardputer.begin(cfg, true);  // true = enable keyboard
  activeSoundsDir = SOUNDS_DIR;
  applyVolume();

  Serial.begin(115200);

  sdSPI.begin(SD_SCK, SD_MISO, SD_MOSI, SD_CS);
  sdOk = SD.begin(SD_CS, sdSPI, 20000000);
  if (!sdOk) Serial.println("SD card mount failed");

  buildKeyMap();

  lastBatt  = M5Cardputer.Power.getBatteryLevel();
  battAccum = (float)lastBatt;

  drawCat();
  drawBattery();
  drawVolume();
  lastTick = millis();
}

void loop() {
  M5Cardputer.update();

  // 1-second battery tick
  if (millis() - lastTick >= 1000) {
    lastTick = millis();
    int newBatt = M5Cardputer.Power.getBatteryLevel();
    battAccum += (newBatt - battAccum) * 0.01f;
    if (fabsf((float)lastBatt - battAccum) >= 0.55f)
      lastBatt = (int)roundf(battAccum);
    drawBattery();
  }

  if (M5Cardputer.Keyboard.isChange() && M5Cardputer.Keyboard.isPressed()) {
    Keyboard_Class::KeysState status = M5Cardputer.Keyboard.keysState();

    if (status.enter) { pickFolder(); return; }

    // Handle volume keys; find first letter key for sound
    char startKey = 0;
    for (char c : status.word) {
      handleVolumeKey(c, status.fn);
      if (c >= 'a' && c <= 'z' && !startKey) startKey = c;
    }

    // Chain playback: if a letter key interrupts a sound, play that key next.
    // Loop exits on space, natural end, or a key with no assigned sound.
    char next = startKey;
    while (next >= 'a' && next <= 'z') {
      int         idx = next - 'a';
      SoundEntry& e   = keyMap[idx];
      if (e.sdPath.isEmpty() && !e.embData) break;
      showMouth();
      if (!e.sdPath.isEmpty()) {
        drawFilename(e.sdPath);
        String pl = e.sdPath; pl.toLowerCase();
        next = pl.endsWith(".mp3") ? streamMp3(e.sdPath) : streamWav(e.sdPath);
      } else {
        String embName = String((char)('a' + idx)) + ".wav";
        drawFilename(embName);
        next = playEmbeddedWav(e.embData, e.embLen);
      }
      clearMouth();
      clearProgress();
    }
    if (next == ' ' || next == '\r') drawFilename("");
    if (next == '\r') { pickFolder(); return; }
  }
}
