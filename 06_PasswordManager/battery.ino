// =============================================================
//  battery.ino  —  AXP2101 battery telemetry
//
//  The AXP2101 is connected to the shared I2C bus at address 0x34.
//  Battery presence is reported by PMU_STATUS1 bit 3 and the fuel-gauge
//  percentage is available in register 0xA4.
// =============================================================

#define AXP2101_ADDR              0x34
#define AXP2101_STATUS1_REG       0x00
#define AXP2101_BATTERY_PERCENT_REG 0xA4
#define AXP2101_BATTERY_PRESENT   0x08

static bool batteryAvailableState = false;
static uint8_t batteryPercentState = 0;

static bool axpReadRegister(uint8_t reg, uint8_t &value) {
  Wire.beginTransmission(AXP2101_ADDR);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom((uint8_t)AXP2101_ADDR, (uint8_t)1) != 1) return false;
  value = Wire.read();
  return true;
}

bool batteryUpdate() {
  uint8_t status = 0;
  uint8_t percent = 0;
  bool present = axpReadRegister(AXP2101_STATUS1_REG, status) &&
                 (status & AXP2101_BATTERY_PRESENT);
  bool valid = present && axpReadRegister(AXP2101_BATTERY_PERCENT_REG, percent) &&
               percent <= 100;

  batteryAvailableState = valid;
  if (valid) batteryPercentState = percent;
  return valid;
}

void batteryInit() {
  batteryUpdate();
  Serial.printf("[BATTERY] AXP2101 %s%s\n",
                batteryAvailableState ? "battery detected" : "battery unavailable",
                batteryAvailableState ? "" : " (no battery or invalid gauge data)");
}

bool batteryAvailable() {
  return batteryAvailableState;
}

uint8_t batteryPercent() {
  return batteryPercentState;
}
