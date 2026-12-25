#include <SPI.h>
#include <SdFat.h>
#include <Wire.h>
#include <SparkFunBME280.h>
#include <Adafruit_ADS1X15.h>
// #include <avr/wdt.h>   // uncomment with WATCHDOG_ENABLED below

// Diagnostics — leave 1 until the problem is resolved
#define DEBUG_LOG 0

// If the loop ever hangs, auto-reset after 8 s.  Safe with
// PREALLOCATE_MB=0 (longest normal op is SD init, ~<500 ms).
// If you enable PREALLOCATE, use WDTO_8S or longer.
// #define WATCHDOG_ENABLED

// ------------------------------------------------------------------
// SdFat configuration
// ------------------------------------------------------------------
SdFat sd;
File dataFile;

const int chipSelect = 10;

#define SPI_CLOCK SD_SCK_MHZ(40) //if unstable change this to 4
#define SD_CONFIG SdSpiConfig(chipSelect, DEDICATED_SPI, SPI_CLOCK)

// preallocate memory kB
const uint32_t PREALLOCATE_MEM = 0;

bool sdInitialized = false;
// ------------------------------------------------------------------

const int SWITCH_PIN = 4;          // Digital button pin
bool lastButtonState = HIGH;
bool buttonState = HIGH;
bool loggingActive = false;
unsigned long lastDebounceTime = 0;
const unsigned long debounceDelay = 50;

BME280 bme280;
bool bmeConnected = false;

Adafruit_ADS1115 ads1, ads2, ads3, ads4;
bool ads1Connected = false, ads2Connected = false;
bool ads3Connected = false, ads4Connected = false;

// buffer — Nano has 2 KB total RAM.
char currentFilename[20];        // was 15 — overflow bug in fallback path
char lineBuffer[128];            // worst-case row ~103 chars

// the lowest read interval seems to be 20ms, 20 ms is stable...
unsigned long lastLogMicros = 0;
const unsigned long logIntervalMicros = 20000;

// Sync every write.  Cost ~2-5 ms/sample, 
const unsigned int FLUSH_EVERY_N = 1;
unsigned int samplesSinceFlush = 0;

unsigned long sampleCount = 0;
unsigned long runStartMicros = 0;

void setup() {
  Serial.begin(115200);
  //while (!Serial);
  pinMode(SWITCH_PIN, INPUT_PULLUP);
  analogReadResolution(14);
#ifdef WATCHDOG_ENABLED
  wdt_enable(WDTO_8S);
#endif

  initSDCard();
  initI2CDevices();

  if (bmeConnected) initialisation_BME_sensor();

  Serial.println(F("System Ready"));
}

void loop() {
#ifdef WATCHDOG_ENABLED
  wdt_reset();
#endif

  bool reading = digitalRead(SWITCH_PIN);
  if (reading != lastButtonState) lastDebounceTime = millis();
  if ((millis() - lastDebounceTime) > debounceDelay) {
    if (reading != buttonState) {
      buttonState = reading;
      if (buttonState == LOW) toggleDataLogging();
    }
  }
  lastButtonState = reading;

  if (loggingActive && sdInitialized) {
    if (micros() - lastLogMicros >= logIntervalMicros) {
      writeDataToSD();     // reads sensors + writes + syncs
      if (loggingActive) sampleCount++;

      lastLogMicros += logIntervalMicros;
      if (micros() - lastLogMicros >= logIntervalMicros)
        lastLogMicros = micros();
    }
  }
}

void initSDCard() {
  Serial.print(F("SD Card (SdFat)... "));
  if (!sd.begin(SD_CONFIG)) {
    Serial.print(F("Failed. sdErr="));
    Serial.print(sd.sdErrorCode());
    Serial.print(F(" sdErrData="));
    Serial.println(sd.sdErrorData());
    sdInitialized = false;
    return;
  }
  Serial.println(F("OK"));
  sdInitialized = true;
}

void initI2CDevices() {
  Wire.begin();
  Wire.setWireTimeout(25000, true);   // best-effort I2C hang guard
  Wire.setClock(400000);

  bme280.setI2CAddress(0x76);
  if (bme280.beginI2C() == 1) bmeConnected = true;

  ads1Connected = ads1.begin(0x48);
  if (ads1Connected) { ads1.setGain(GAIN_SIXTEEN); ads1.setDataRate(RATE_ADS1115_860SPS); }
  ads2Connected = ads2.begin(0x49);
  if (ads2Connected) { ads2.setGain(GAIN_SIXTEEN); ads2.setDataRate(RATE_ADS1115_860SPS); }
  ads3Connected = ads3.begin(0x4A);
  if (ads3Connected) { ads3.setGain(GAIN_SIXTEEN); ads3.setDataRate(RATE_ADS1115_860SPS); }
  ads4Connected = ads4.begin(0x4B);
  if (ads4Connected) { ads4.setGain(GAIN_SIXTEEN); ads4.setDataRate(RATE_ADS1115_860SPS); }
}

void toggleDataLogging() {
  if (!sdInitialized) { Serial.println(F("SD not ready")); return; }
  if (!loggingActive) startLogging();
  else                stopLogging();
}

void startLogging() {
  createLogFilename();
  dataFile = sd.open(currentFilename, FILE_WRITE);
  if (!dataFile) {
    Serial.print(F("File create failed. sdError="));
    Serial.println(sd.sdErrorCode());
    return;
  }

  if (PREALLOCATE_MEM > 0) {
    uint32_t sz = PREALLOCATE_MEM * 1000UL;
    unsigned long t0 = millis();
    if (!dataFile.preAllocate(sz)) Serial.println(F("PreAllocate failed"));
    else { Serial.print(F("PreAllocate ")); Serial.print(millis()-t0); Serial.println(F(" ms")); }
  }

  loggingActive = true;
  samplesSinceFlush = 0;
  sampleCount = 0;
  runStartMicros = micros();
  lastLogMicros  = micros();

  Serial.print(F("Logging to: "));
  Serial.println(currentFilename);

  writeCSVHeader();
}

void stopLogging() {
  if (dataFile) {
    dataFile.sync();
    dataFile.close();
  }
  loggingActive = false;

  if (sampleCount > 0 && runStartMicros) {
    unsigned long elapsedUs = micros() - runStartMicros;
    float hz = (float)sampleCount * 1000000.0f / (float)elapsedUs;
    Serial.print(F("Samples: ")); Serial.print(sampleCount);
    Serial.print(F("  Actual rate: ")); Serial.print(hz, 1);
    Serial.println(F(" Hz"));
  }

  Serial.print(F("Stopped: "));
  Serial.println(currentFilename);
  currentFilename[0] = '\0';
}

void abortLogging(const __FlashStringHelper* stage) {
  Serial.print(F("SD failure at "));
  Serial.print(stage);
  Serial.print(F(". sdErr="));
  Serial.print(sd.sdErrorCode());
  Serial.print(F(" sdErrData="));
  Serial.println(sd.sdErrorData());
  if (dataFile) dataFile.close();
  loggingActive = false;
  currentFilename[0] = '\0';
}

void createLogFilename() {
  for (int i = 1; i < 1000; i++) {
    sprintf(currentFilename, "LOG%03d.CSV", i);
    if (!sd.exists(currentFilename)) return;
  }
  sprintf(currentFilename, "LOG%lu.CSV", millis());
}

void writeCSVHeader() {
  if (!dataFile) return;
  dataFile.print(F("Timestamp,Temp(C),Press(hPa),A0,A1,A2,A3"));
  if (ads1Connected) dataFile.print(F(",ADS1_01,ADS1_23"));
  if (ads2Connected) dataFile.print(F(",ADS2_01,ADS2_23"));
  if (ads3Connected) dataFile.print(F(",ADS3_01,ADS3_23"));
  if (ads4Connected) dataFile.print(F(",ADS4_01,ADS4_23"));
  dataFile.println();
  if (!dataFile.sync());// abortLogging(Serial.print(const char["header-sync"]));//const char["header-sync"]);
}

// Reads sensors and writes ONE row directly into lineBuffer — no
// intermediate float array (saves ~64 B of SRAM on the Nano).
void writeDataToSD() {
  if (!dataFile) return;

  char *p = lineBuffer;

  // 1. Timestamp
  ultoa(millis(), p, 10);
  p += strlen(p);

  // 2. BME280 (temp, pressure)
  *p++ = ',';
  if (bmeConnected) {
    dtostrf(bme280.readTempC(), 0, 2, p);              p += strlen(p);
  } else { *p++ = '0'; }
  *p++ = ',';
  if (bmeConnected) {
    dtostrf(bme280.readFloatPressure() / 100.0f, 0, 2, p); p += strlen(p);
  } else { *p++ = '0'; }

  // 3. Analog A0..A3
  for (int i = 0; i < 4; i++) {
    *p++ = ',';
    itoa(analogRead(i), p, 10);
    p += strlen(p);
  }

  // 4. ADS1115 differential pairs
  if (ads1Connected) {
    *p++ = ','; itoa(ads1.readADC_Differential_0_1(), p, 10); p += strlen(p);
    *p++ = ','; itoa(ads1.readADC_Differential_2_3(), p, 10); p += strlen(p);
  }
  if (ads2Connected) {
    *p++ = ','; itoa(ads2.readADC_Differential_0_1(), p, 10); p += strlen(p);
    *p++ = ','; itoa(ads2.readADC_Differential_2_3(), p, 10); p += strlen(p);
  }
  if (ads3Connected) {
    *p++ = ','; itoa(ads3.readADC_Differential_0_1(), p, 10); p += strlen(p);
    *p++ = ','; itoa(ads3.readADC_Differential_2_3(), p, 10); p += strlen(p);
  }
  if (ads4Connected) {
    *p++ = ','; itoa(ads4.readADC_Differential_0_1(), p, 10); p += strlen(p);
    *p++ = ','; itoa(ads4.readADC_Differential_2_3(), p, 10); p += strlen(p);
  }

  *p++ = '\r';
  *p++ = '\n';

  size_t len = (size_t)(p - lineBuffer);
  size_t written = dataFile.write((const uint8_t*)lineBuffer, len);
  if (written != len) { return; }// abortLogging(F("write"));

#if DEBUG_LOG
  static bool firstWrite = false;
  if (!firstWrite) { Serial.println(F("[dbg] first write OK")); firstWrite = true; }
#endif

  if (++samplesSinceFlush >= FLUSH_EVERY_N) {
    if (!dataFile.sync()) { return; }// abortLogging(F("sync"));
    samplesSinceFlush = 0;
#if DEBUG_LOG
    static bool firstSync = false;
    if (!firstSync) { Serial.println(F("[dbg] first sync OK")); firstSync = true; }
#endif
  }
}

void initialisation_BME_sensor() {
  bme280.readFloatHumidity();
  bme280.readFloatPressure();
  bme280.readFloatAltitudeMeters();
  bme280.readTempC();
  Serial.print(F("Humidity: "));
  Serial.print(bme280.readFloatHumidity(), 0);
  Serial.print(F(" Pressure: "));
  Serial.print(bme280.readFloatPressure());
  Serial.print(F(" Locally Adjusted Altitude: "));
  Serial.print(bme280.readFloatAltitudeMeters(), 1);
  Serial.print(F(" Temp: "));
  Serial.print(bme280.readTempC(), 2);
  Serial.println();
}
