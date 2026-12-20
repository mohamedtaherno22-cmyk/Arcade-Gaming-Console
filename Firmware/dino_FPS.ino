// Vibe coded with Claude

/*
 * Dino Run - DIY console firmware
 * Board : ESP32-C3 SuperMini
 * Screen: 128x64 SH1106 I2C OLED
 * Input : 4 buttons, dual-axis joystick (+ click), vibration motor (haptics)
 *
 * Libraries (Library Manager): "U8g2" by olikraus
 * Board package: esp32 by Espressif
 *
 * Controls
 *   JUMP : SW1, SW4, joystick UP, joystick click (SW5)
 *   DUCK : SW2, SW3, joystick DOWN   (in the air = fast fall)
 *   Any button starts / restarts the game.
 *   Hold jump longer = higher jump.
 *
 * Original game idea / credits: https://github.com/TextZip/Dino-Game-Arduino-Edition
 */

#include <Arduino.h>
#include <U8g2lib.h>
#include <Preferences.h>

// ---------------- Pins (from schematic) ----------------
#define PIN_SCL   5
#define PIN_SDA   6
#define PIN_SW5   7    // joystick click
#define PIN_MOTOR 10   // -> 240R -> 2N2222 base
#define PIN_SW1   4
#define PIN_SW2   21
#define PIN_SW3   20
#define PIN_SW4   3
#define PIN_VRX   0
#define PIN_VRY   1

// Joystick: set to 1 if UP/DOWN feel swapped on your module
#define JOY_INVERT_Y 0
#define JOY_LOW   1200   // 12-bit ADC, centre ~2048
#define JOY_HIGH  2900

// ---------------- Display ----------------
U8G2_SH1106_128X64_NONAME_F_HW_I2C u8g2(U8G2_R0, U8X8_PIN_NONE, PIN_SCL, PIN_SDA);

// ---------------- Game constants ----------------
const int   GROUND_Y   = 60;     // y of the ground line
const int   DINO_X     = 10;
const int   DINO_W     = 16;
const int   DINO_H     = 16;
const int   DUCK_H     = 9;
const int   FRAME_MS   = 40;     // 25 fps
const float GRAVITY    = 0.55f;
const float JUMP_V     = 5.5f;
const int   MAX_OBS    = 3;

// ---------------- Sprites (16 bits per row, MSB = left pixel) ----------------
static const uint16_t DINO_BODY[14] = {
  0x07F8, 0x0DFC, 0x0FFC, 0x0FFC, 0x0F80, 0x0FF0, 0x8F80,
  0x8FC0, 0xDFC0, 0xFFC0, 0xFFC0, 0x7FC0, 0x3F80, 0x1F80
};
static const uint16_t DINO_LEGS[2][2] = {
  {0x0C60, 0x0C00},
  {0x0C60, 0x0060}
};

// ---------------- State ----------------
enum GameState { ST_MENU, ST_PLAYING, ST_OVER };
GameState state = ST_MENU;

struct Obstacle {
  bool    active;
  uint8_t type;   // 0 small cactus, 1 big cactus, 2 double cactus, 3 bird
  float   x;
  int8_t  alt;    // bird: height of its bottom above ground
};
Obstacle obs[MAX_OBS];

struct Cloud { float x; int y; };
Cloud clouds[2];

Preferences prefs;

float    dinoY = 0;        // height above ground
float    vyDino = 0;
float    speedPx = 3.0f;
float    scoreF = 0;
uint32_t hiScore = 0;
float    groundX = 0;
float    nextGap = 80;
uint32_t frameCount = 0;
uint32_t lastFrame = 0;
uint32_t overAt = 0;
int      lastMilestone = 0;
bool     ducking = false;

// ---------------- Input ----------------
bool inJump, inDuck, inAny, prevAny;

void readInputs() {
  bool b1 = !digitalRead(PIN_SW1);
  bool b2 = !digitalRead(PIN_SW2);
  bool b3 = !digitalRead(PIN_SW3);
  bool b4 = !digitalRead(PIN_SW4);
  bool b5 = !digitalRead(PIN_SW5);

  int vy = analogRead(PIN_VRY);
  bool up   = vy < JOY_LOW;
  bool down = vy > JOY_HIGH;
#if JOY_INVERT_Y
  bool t = up; up = down; down = t;
#endif

  inJump = b1 || b4 || b5 || up;
  inDuck = b2 || b3 || down;
  prevAny = inAny;
  inAny = b1 || b2 || b3 || b4 || b5 || up || down;
}

// ---------------- Haptics (non-blocking) ----------------
uint32_t motorUntil = 0;
void buzz(uint16_t ms) {
  digitalWrite(PIN_MOTOR, HIGH);
  motorUntil = millis() + ms;
}
void motorUpdate() {
  if (motorUntil && (int32_t)(millis() - motorUntil) >= 0) {
    digitalWrite(PIN_MOTOR, LOW);
    motorUntil = 0;
  }
}

// ---------------- Helpers ----------------
void obsDims(uint8_t t, int &w, int &h) {
  switch (t) {
    case 0: w = 9;  h = 14; break;
    case 1: w = 9;  h = 18; break;
    case 2: w = 20; h = 14; break;
    default: w = 16; h = 10; break;
  }
}

void obsTop(const Obstacle &o, int h, int &top) {
  top = (o.type == 3) ? GROUND_Y - o.alt - h : GROUND_Y - h;
}

bool overlap(int ax, int ay, int aw, int ah, int bx, int by, int bw, int bh) {
  return ax < bx + bw && ax + aw > bx && ay < by + bh && ay + ah > by;
}

void drawRows(int x, int y, const uint16_t *rows, int n) {
  for (int r = 0; r < n; r++) {
    uint16_t row = rows[r];
    for (int c = 0; c < 16; c++) {
      if (row & (0x8000 >> c)) u8g2.drawPixel(x + c, y + r);
    }
  }
}

// ---------------- Game logic ----------------
void resetGame() {
  for (int i = 0; i < MAX_OBS; i++) obs[i].active = false;
  dinoY = 0; vyDino = 0;
  speedPx = 3.0f;
  scoreF = 0;
  lastMilestone = 0;
  nextGap = 70;
  groundX = 0;
  clouds[0] = { 90, 8 };
  clouds[1] = { 20, 18 };
}

void spawnObstacle() {
  for (int i = 0; i < MAX_OBS; i++) {
    if (!obs[i].active) {
      obs[i].active = true;
      obs[i].x = 128;
      if (scoreF > 250 && random(4) == 0) {
        obs[i].type = 3;
        obs[i].alt = random(2) ? 12 : 28;   // 12 = duck under, 28 = run under / jump timing
      } else {
        obs[i].type = random(3);
        obs[i].alt = 0;
      }
      nextGap = random(60, 110) + speedPx * 12;
      return;
    }
  }
}

void gameOver() {
  state = ST_OVER;
  overAt = millis();
  if ((uint32_t)scoreF > hiScore) {
    hiScore = (uint32_t)scoreF;
    prefs.putUInt("hi", hiScore);
  }
  buzz(350);
}

void updateGame() {
  frameCount++;
  bool onGround = (dinoY <= 0);

  // Jump
  if (inJump && onGround) {
    vyDino = JUMP_V;
    dinoY = 0.01f;
    buzz(20);
  }
  // Variable jump height
  if (!inJump && vyDino > 2.5f) vyDino = 2.5f;
  // Fast fall
  if (inDuck && !onGround) vyDino -= 1.0f;

  if (dinoY > 0 || vyDino > 0) {
    dinoY += vyDino;
    vyDino -= GRAVITY;
    if (dinoY <= 0) { dinoY = 0; vyDino = 0; }
  }
  onGround = (dinoY <= 0);
  ducking = inDuck && onGround;

  // Difficulty / score
  speedPx = min(3.0f + scoreF / 200.0f, 7.0f);
  scoreF += speedPx * 0.1f;
  int ms = (int)scoreF / 100;
  if (ms > lastMilestone) { lastMilestone = ms; buzz(60); }

  // World scroll
  groundX += speedPx;
  for (int i = 0; i < 2; i++) {
    clouds[i].x -= 0.4f;
    if (clouds[i].x < -16) { clouds[i].x = 128 + random(30); clouds[i].y = random(4, 24); }
  }

  // Obstacles
  float lastX = -1000;
  bool any = false;
  for (int i = 0; i < MAX_OBS; i++) {
    if (!obs[i].active) continue;
    obs[i].x -= speedPx;
    if (obs[i].x < -24) { obs[i].active = false; continue; }
    any = true;
    if (obs[i].x > lastX) lastX = obs[i].x;
  }
  if (!any || lastX < 128 - nextGap) spawnObstacle();

  // Collision
  int dx, dy, dw, dh;
  if (ducking) {
    dx = DINO_X + 1; dw = 20; dh = DUCK_H - 2; dy = GROUND_Y - DUCK_H + 1;
  } else {
    dx = DINO_X + 3; dw = 10; dh = 13;
    dy = GROUND_Y - DINO_H - (int)dinoY + 2;
  }
  for (int i = 0; i < MAX_OBS; i++) {
    if (!obs[i].active) continue;
    int w, h, top;
    obsDims(obs[i].type, w, h);
    obsTop(obs[i], h, top);
    if (overlap(dx, dy, dw, dh, (int)obs[i].x + 1, top + 1, w - 2, h - 2)) {
      gameOver();
      return;
    }
  }
}

// ---------------- Drawing ----------------
void drawCactusUnit(int x, int top, int h) {
  u8g2.drawBox(x + 3, top, 3, h);                 // trunk
  u8g2.drawBox(x, top + 4, 2, 5);                 // left arm
  u8g2.drawBox(x, top + 8, 4, 2);
  u8g2.drawBox(x + 7, top + 2, 2, 5);             // right arm
  u8g2.drawBox(x + 5, top + 6, 4, 2);
}

void drawBird(int x, int y) {
  u8g2.drawBox(x + 3, y + 4, 11, 3);              // body
  u8g2.drawBox(x, y + 3, 4, 3);                   // head
  u8g2.drawPixel(x - 1, y + 4);                   // beak
  u8g2.drawBox(x + 13, y + 3, 3, 2);              // tail
  if ((frameCount / 4) & 1) {                     // wings
    u8g2.drawLine(x + 6, y + 3, x + 10, y);
    u8g2.drawLine(x + 7, y + 3, x + 11, y);
  } else {
    u8g2.drawLine(x + 6, y + 7, x + 10, y + 10);
    u8g2.drawLine(x + 7, y + 7, x + 11, y + 10);
  }
}

void drawDino(bool running) {
  int leg = running ? ((frameCount / 3) & 1) : 0;
  if (ducking) {
    int top = GROUND_Y - DUCK_H;
    u8g2.drawBox(DINO_X, top + 2, 16, 5);          // body
    u8g2.drawBox(DINO_X + 14, top, 8, 6);          // head
    u8g2.setDrawColor(0);
    u8g2.drawPixel(DINO_X + 18, top + 1);          // eye
    u8g2.setDrawColor(1);
    u8g2.drawBox(DINO_X + 3, top + 7, 2, 2);       // legs
    u8g2.drawBox(DINO_X + 10, top + 7, 2, 2);
    if (leg) u8g2.drawBox(DINO_X + 3, top + 7, 2, 1);
  } else {
    int y = GROUND_Y - DINO_H - (int)dinoY;
    drawRows(DINO_X, y, DINO_BODY, 14);
    int l = (dinoY > 0) ? 0 : leg;
    drawRows(DINO_X, y + 14, DINO_LEGS[l], 2);
  }
}

void drawCloud(int x, int y) {
  u8g2.drawHLine(x + 3, y, 8);
  u8g2.drawHLine(x, y + 1, 15);
  u8g2.drawHLine(x + 2, y + 2, 11);
}

void drawWorld(bool scrolling) {
  for (int i = 0; i < 2; i++) drawCloud((int)clouds[i].x, clouds[i].y);

  u8g2.drawHLine(0, GROUND_Y, 128);
  for (int i = 0; i < 9; i++) {
    int x = (i * 29 + 1024 - (int)groundX) % 128;
    u8g2.drawHLine(x, GROUND_Y + 3, 2 + (i & 1) * 2);
  }

  for (int i = 0; i < MAX_OBS; i++) {
    if (!obs[i].active) continue;
    int w, h, top;
    obsDims(obs[i].type, w, h);
    obsTop(obs[i], h, top);
    int x = (int)obs[i].x;
    if (obs[i].type == 3)      drawBird(x, top);
    else if (obs[i].type == 2) { drawCactusUnit(x, top, h); drawCactusUnit(x + 11, top, h); }
    else                       drawCactusUnit(x, top, h);
  }
}

void drawHUD() {
  char buf[24];
  u8g2.setFont(u8g2_font_5x7_tr);
  snprintf(buf, sizeof(buf), "HI %05lu  %05lu", (unsigned long)hiScore, (unsigned long)scoreF);
  u8g2.drawStr(128 - u8g2_GetStrWidth(u8g2.getU8g2(), buf) - 1, 8, buf);
}

void render() {
  u8g2.clearBuffer();
  switch (state) {
    case ST_MENU:
      drawWorld(false);
      drawDino(true);
      u8g2.setFont(u8g2_font_10x20_tr);
      u8g2.drawStr(24, 28, "DINO RUN");
      u8g2.setFont(u8g2_font_5x7_tr);
      if ((millis() / 500) & 1) u8g2.drawStr(26, 42, "Press any button");
      {
        char buf[16];
        snprintf(buf, sizeof(buf), "HI %05lu", (unsigned long)hiScore);
        u8g2.drawStr(2, 8, buf);
      }
      break;

    case ST_PLAYING:
      drawWorld(true);
      drawDino(true);
      drawHUD();
      break;

    case ST_OVER:
      drawWorld(false);
      drawDino(false);
      drawHUD();
      u8g2.setFont(u8g2_font_8x13B_tr);
      u8g2.drawStr(28, 30, "GAME OVER");
      u8g2.setFont(u8g2_font_5x7_tr);
      if (millis() - overAt > 600) u8g2.drawStr(26, 42, "Press any button");
      break;
  }
  u8g2.sendBuffer();
}

// ---------------- Arduino ----------------
void setup() {
  pinMode(PIN_SW1, INPUT_PULLUP);
  pinMode(PIN_SW2, INPUT_PULLUP);
  pinMode(PIN_SW3, INPUT_PULLUP);
  pinMode(PIN_SW4, INPUT_PULLUP);
  pinMode(PIN_SW5, INPUT_PULLUP);
  pinMode(PIN_MOTOR, OUTPUT);
  digitalWrite(PIN_MOTOR, LOW);
  analogReadResolution(12);

  u8g2.begin();
  u8g2.setBusClock(400000);
  u8g2.setFontMode(1);
  u8g2.setDrawColor(1);

  prefs.begin("dino", false);
  hiScore = prefs.getUInt("hi", 0);

  randomSeed(esp_random());
  resetGame();
  buzz(80);
}

void loop() {
  readInputs();
  motorUpdate();

  uint32_t now = millis();
  if (now - lastFrame < FRAME_MS) return;
  lastFrame = now;

  bool pressedEdge = inAny && !prevAny;

  switch (state) {
    case ST_MENU:
      groundX += 3; frameCount++;
      if (pressedEdge) { resetGame(); state = ST_PLAYING; }
      break;
    case ST_PLAYING:
      updateGame();
      break;
    case ST_OVER:
      if (pressedEdge && now - overAt > 600) { resetGame(); state = ST_PLAYING; }
      break;
  }
  render();
}
