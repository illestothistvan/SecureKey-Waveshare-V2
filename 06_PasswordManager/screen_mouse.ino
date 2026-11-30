// =============================================================
//  screen_mouse.ino  —  Touchpad-style HID mouse controller
//
//  One-finger motion moves the host pointer. A short tap sends a left click.
//  Two-finger vertical motion sends a wheel report, matching the natural
//  scrolling direction used by macOS trackpads.
// =============================================================

static int8_t clampMouseValue(int16_t value) {
  if (value > 127) return 127;
  if (value < -127) return -127;
  return (int8_t)value;
}

static void sendMouseMove(int16_t dx, int16_t dy, int16_t wheel) {
  if (settings.bleEnabled && hidBleCompiled() && hidBleConnected() && bleAuthorized)
    hidBleMouseMove(clampMouseValue(dx), clampMouseValue(dy), clampMouseValue(wheel));

  if (settings.usbHidEnabled && hidUsbCompiled() && hidUsbMounted())
    hidUsbMouseMove(clampMouseValue(dx), clampMouseValue(dy), clampMouseValue(wheel));
}

void drawMouse() {
  gfx->fillScreen(C_BLACK);
  drawStatusBar();
  drawNavBar("Mouse", true, nullptr);

  const int16_t cx = LCD_WIDTH / 2;
  gfx->drawRoundRect(cx - 70, 142, 140, 108, 18, C_BLUE);
  gfx->drawRoundRect(cx - 66, 146, 132, 100, 14, C_GRAY_1);
  gfx->drawFastHLine(cx - 48, 220, 96, C_BLUE);
  gfx->drawFastVLine(cx, 220, 18, C_BLUE);
  gfx->drawFastVLine(cx + 1, 220, 18, C_BLUE);

  textCenter(278, "Touch to click", 2, C_WHITE, cx);
  textCenter(310, "One finger: move", 1, C_GRAY_4, cx);
  textCenter(330, "Two fingers: scroll", 1, C_GRAY_4, cx);
  textCenter(368, "BLE / USB mouse", 1, C_GRAY_3, cx);
  flushScreen();
}

void onTapMouse(int16_t tx, int16_t ty) {
  (void)tx; (void)ty;
  if (settings.bleEnabled && hidBleCompiled() && hidBleConnected() && bleAuthorized)
    hidBleMouseClick();
  if (settings.usbHidEnabled && hidUsbCompiled() && hidUsbMounted())
    hidUsbMouseClick();
  ledSet(settings.strictSecurity ? 0xFF0000 : 0x0000FF, 80);
}

void onMouseDrag(int16_t dx, int16_t dy, bool twoFinger) {
  if (twoFinger) {
    // Natural scrolling: moving fingers upward scrolls the host view upward.
    int16_t wheel = (int16_t)(-dy / 4);
    if (wheel == 0 && dy != 0) wheel = dy < 0 ? 1 : -1;
    sendMouseMove(0, 0, wheel);
  } else {
    // Slight gain makes the small AMOLED panel feel closer to a laptop pad.
    sendMouseMove((int16_t)(dx * 2), (int16_t)(dy * 2), 0);
  }
}
