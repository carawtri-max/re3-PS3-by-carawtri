// ps3_pad.cpp -- the glfw* calls of the game's input code (see ps3_glfw.h),
// on the DualShock 3 + USB Keyboard & Mouse (ps3_kbm).

#include "common.h"
#include "crossplatform.h"
#include "Pad.h"
#include "Frontend.h"
#include "World.h"
#include "PlayerPed.h"
#include "Camera.h"
#include "WeaponType.h"

#include <io/pad.h>
#include <sys/systime.h>
#include <string.h>

#include "ps3_platform.h"
#include "ps3_kbm.h"
#include "skeleton.h"
#include "Clock.h"
#include "Weather.h"
#include "Hud.h"
#include "Vehicle.h"
#include "Timer.h"
#include "Weapon.h"
#include <stdio.h>
#include <math.h>
#include "Radar.h"
#include "Streaming.h"
#include "ModelIndices.h"
extern void WeaponCheat();
extern void PS3_SpawnVehicle(int model);
bool gPS3ShowPcOverlay = true;



#define STICK_CENTER 128
#define PLAY_PORT 0	// pad number 1

static padInfo2 info;
static padData data;
static int initialized;
static int connected;
static int port = -1;
static int nopad;

static bool g_kbm_inited = false;
static PS3KBMState g_kbm_state;
static double g_virtual_cursor_x = 640.0;
static double g_virtual_cursor_y = 360.0;

static unsigned char buttons[15];
static float axes[6];
// Pressure of each button, by the game's button id (ControllerConfig.cpp
// MapIdToButtonId: 1 circle, 2 cross, 3 square, 4 triangle, 5 L2, 6 R2,
// 7 L1, 8 R1, 13..16 d-pad up/right/down/left); 0 = no pressure sensor.
static unsigned char pressure[17];

// Gamepad settings > STICK SETTINGS: dead zones, percent / 5, 1..14 = 5%..70%,
// 6 = 30% (the 0.3 the game always had).
int8 gPS3DeadzoneL = 6, gPS3DeadzoneR = 6;

float
PS3_PadDeadzone(bool right)
{
	int v = right ? gPS3DeadzoneR : gPS3DeadzoneL;
	if (v < 1 || v > 14)
		v = 6;
	return v * 0.05f;
}

static void
ReleaseAll(void)
{
	// "at rest", not zero: zero is a stick pushed all the way
	memset(&data, 0, sizeof(data));
	data.ANA_R_H = data.ANA_R_V = STICK_CENTER;
	data.ANA_L_H = data.ANA_L_V = STICK_CENTER;
}

void
PS3_PadInit(void)
{
	if (initialized)
		return;
	s32 ret = ioPadInit(7);
	PS3_Logf("[pad] ioPadInit ret=%d", (int)ret);
	PS3_Logf("[pad] dead zones: left %d%%, right %d%%", (int)(PS3_PadDeadzone(false) * 100.0f + 0.5f),
	         (int)(PS3_PadDeadzone(true) * 100.0f + 0.5f));
	if (ret < 0)
		return;
	initialized = 1;
	// pressure: L2/R2 read as analog triggers
	for (int i = 0; i < MAX_PORT_NUM; i++)
		ioPadSetPressMode(i, PAD_PRESS_MODE_ON);
	memset(&info, 0, sizeof(info));
	ReleaseAll();
	port = -1;
	connected = 0;

	if (!g_kbm_inited) {
		ps3_kbm_init("/dev_hdd0/game/RE3PS3000/USRDIR");
		memset(&g_kbm_state, 0, sizeof(g_kbm_state));
		g_kbm_inited = true;
	}
}

void
PS3_PadShutdown(void)
{
	if (g_kbm_inited) {
		ps3_kbm_shutdown();
		g_kbm_inited = false;
	}
	if (!initialized)
		return;
	PS3_PadRumble(0);
	ioPadEnd();
	initialized = 0;
	connected = 0;
	port = -1;
}

static padData portData[MAX_PORT_NUM];	// each pad's last poll
static bool portOn[MAX_PORT_NUM];
static bool portWaitInput[MAX_PORT_NUM];	// log its first input
static int portFailures[MAX_PORT_NUM];

static void
CenterData(padData *d)
{
	memset(d, 0, sizeof(*d));
	d->ANA_R_H = d->ANA_R_V = STICK_CENTER;
	d->ANA_L_H = d->ANA_L_V = STICK_CENTER;
}

static void
PadReinit(const char *why)
{
	s32 a = ioPadEnd();
	s32 b = ioPadInit(7);
	for (int i = 0; i < MAX_PORT_NUM; i++) {
		ioPadSetPressMode(i, PAD_PRESS_MODE_ON);
		portOn[i] = false;
		portFailures[i] = 0;
		CenterData(&portData[i]);
	}
	PS3_Logf("[pad] ioPad restarted (%s): end=%d init=%d", why, (int)a, (int)b);
	port = -1;
	nopad = 0;
	connected = 0;
	ReleaseAll();
}

static int
StickOff(unsigned v)
{
	int d = (int)v - STICK_CENTER;
	return d < 0 ? -d : d;
}

static bool
HasInput(const padData &d)
{
	return d.BTN_CROSS || d.BTN_CIRCLE || d.BTN_SQUARE || d.BTN_TRIANGLE ||
	       d.BTN_L1 || d.BTN_R1 || d.BTN_L2 || d.BTN_R2 || d.BTN_L3 || d.BTN_R3 ||
	       d.BTN_START || d.BTN_SELECT || d.BTN_UP || d.BTN_DOWN || d.BTN_LEFT || d.BTN_RIGHT ||
	       StickOff(d.ANA_L_H) > 48 || StickOff(d.ANA_L_V) > 48 ||
	       StickOff(d.ANA_R_H) > 48 || StickOff(d.ANA_R_V) > 48;
}

static void
ReadPad(void)
{
	static u32 last_status[MAX_PORT_NUM];
	int i, pads = 0;
	s32 r;

	if (!initialized) {
		ReleaseAll();
		return;
	}

	r = ioPadGetInfo2(&info);
	if (r < 0) {
		if (connected)
			PS3_Logf("[pad] ioPadGetInfo2 failed (%d): pad lost", (int)r);
		connected = 0;
		ReleaseAll();
		if (++nopad == 300)
			PadReinit("GetInfo2 failing");
		return;
	}

	for (i = 0; i < MAX_PORT_NUM; i++) {
		if (info.port_status[i] != last_status[i]) {
			PS3_Logf("[pad] port %d: status 0x%x -> 0x%x", i,
			         (unsigned)last_status[i], (unsigned)info.port_status[i]);
			last_status[i] = info.port_status[i];
		}
		if (info.port_status[i] & 2)
			ioPadClearBuf(i);

		if (i != PLAY_PORT)
			continue;

		bool on = (info.port_status[i] & 1) != 0;
		if (on && !portOn[i]) {
			portOn[i] = true;
			portWaitInput[i] = true;
			portFailures[i] = 0;
			CenterData(&portData[i]);
			ioPadClearBuf(i);
			PS3_Logf("[pad] pad 1 connected: it plays");
		} else if (!on && portOn[i]) {
			portOn[i] = false;
			CenterData(&portData[i]);
			PS3_Log("[pad] pad 1 gone: no control until a pad is number 1 again");
		}
		if (!on)
			continue;
		pads++;

		r = ioPadGetData(i, &portData[i]);
		if (r != 0) {
			if (portFailures[i] < 5)
				PS3_Logf("[pad] ioPadGetData(%d) = %d", i, (int)r);
			if (++portFailures[i] == 180) {
				PadReinit("GetData failing");
				return;
			}
			continue;
		}
		portFailures[i] = 0;
		if (HasInput(portData[i])) {
			if (portWaitInput[i]) {
				portWaitInput[i] = false;
				PS3_Log("[pad] pad 1: first input");
			}
		}
	}

	if (pads == 0) {
		connected = 0;
		port = -1;
		ReleaseAll();
		nopad++;
		return;
	}
	port = PLAY_PORT;
	connected = 1;
	nopad = 0;
	data = portData[PLAY_PORT];
}

static float
Stick(unsigned v)
{
	float f = ((float)v - 128.0f) / 127.0f;
	if (f < -1.0f) f = -1.0f;
	if (f > 1.0f) f = 1.0f;
	return f;
}

static float
Trigger(unsigned digital, unsigned pressure)
{
	// -1 released .. 1 pressed (GLFW)
	float p = pressure / 255.0f;
	if (digital && p < 0.5f)
		p = 1.0f;
	return p * 2.0f - 1.0f;
}

static float
KbmStick(int16_t v)
{
	float f = (float)v / 127.0f;
	if (f < -1.0f) f = -1.0f;
	if (f > 1.0f) f = 1.0f;
	return f;
}


// Forward full USB Keyboard (A-Z, 0-9, Numpad 0-9 + ops, Arrows, Space/Enter/Tab/BS/Esc/Nav)
// directly to re3's real PC RsKeyboardEventHandler so Redefine Controls & Pause Menu work 100% like PC!
static void
PS3_ForwardNumpadEvents(const PS3KBMState &st)
{
	static const struct { unsigned char hid; RwInt32 rs_code; } kKeyMap[] = {
		// Numpad 0-9 & operators
		{ 0x62, rsPADINS   }, { 0x59, rsPADEND   }, { 0x5A, rsPADDOWN  }, { 0x5B, rsPADPGDN  },
		{ 0x5C, rsPADLEFT  }, { 0x5D, rsPAD5     }, { 0x5E, rsPADRIGHT }, { 0x5F, rsPADHOME  },
		{ 0x60, rsPADUP    }, { 0x61, rsPADPGUP  }, { 0x58, rsPADENTER }, { 0x63, rsPADDEL   },
		{ 0x54, rsDIVIDE   }, { 0x55, rsTIMES    }, { 0x56, rsMINUS    }, { 0x57, rsPLUS     },
		// Letters A-Z
		{ 0x04, 'A' }, { 0x05, 'B' }, { 0x06, 'C' }, { 0x07, 'D' }, { 0x08, 'E' }, { 0x09, 'F' },
		{ 0x0A, 'G' }, { 0x0B, 'H' }, { 0x0C, 'I' }, { 0x0D, 'J' }, { 0x0E, 'K' }, { 0x0F, 'L' },
		{ 0x10, 'M' }, { 0x11, 'N' }, { 0x12, 'O' }, { 0x13, 'P' }, { 0x14, 'Q' }, { 0x15, 'R' },
		{ 0x16, 'S' }, { 0x17, 'T' }, { 0x18, 'U' }, { 0x19, 'V' }, { 0x1A, 'W' }, { 0x1B, 'X' },
		{ 0x1C, 'Y' }, { 0x1D, 'Z' },
		// Top row 1-9, 0
		{ 0x1E, '1' }, { 0x1F, '2' }, { 0x20, '3' }, { 0x21, '4' }, { 0x22, '5' },
		{ 0x23, '6' }, { 0x24, '7' }, { 0x25, '8' }, { 0x26, '9' }, { 0x27, '0' },
		// Core PC keys & arrows
		{ 0x28, rsENTER }, { 0x29, rsESC }, { 0x2A, rsBACKSP }, { 0x2B, rsTAB }, { 0x2C, ' ' },
		{ 0x49, rsINS }, { 0x4A, rsHOME }, { 0x4B, rsPGUP }, { 0x4C, rsDEL }, { 0x4D, rsEND }, { 0x4E, rsPGDN },
		{ 0x4F, rsRIGHT }, { 0x50, rsLEFT }, { 0x51, rsDOWN }, { 0x52, rsUP },
	};
	static const int kNumKeys = (int)(sizeof(kKeyMap) / sizeof(kKeyMap[0]));
	static bool prev_down[80] = { false };
	for (int i = 0; i < kNumKeys; i++) {
		bool now = (i < 10) ? (ps3_kbm_is_hid_down(kKeyMap[i].hid) || st.numpad[i]) : ps3_kbm_is_hid_down(kKeyMap[i].hid);
		if (now != prev_down[i]) {
			prev_down[i] = now;
			RsKeyStatus ks;
			ks.keyCharCode = kKeyMap[i].rs_code;
			RsKeyboardEventHandler(now ? rsKEYDOWN : rsKEYUP, &ks);
		}
	}
}


// On-screen PC Toast notification via GTA's native Help Box
static void
PS3_ShowToast(const char *msg)
{
	wchar wbuf[96];
	int i = 0;
	for (; msg[i] && i < 95; i++)
		wbuf[i] = (wchar)(unsigned char)msg[i];
	wbuf[i] = 0;
	CHud::SetHelpMessage(wbuf, true);
}

// Live PC Master + Built-in PC Trainer Hotkeys (F5, F8-F12) with On-Screen Popups
static void
PS3_ProcessPCHotkeys(void)
{
	static bool pf5 = false, pf8 = false, pf9 = false, pf10 = false, pf11 = false, pf12 = false;
	static int s_weather = 0;
	static int s_time_mode = 0;

	bool f5  = ps3_kbm_is_hid_down(0x3E);
	bool f8  = ps3_kbm_is_hid_down(0x41);
	bool f9  = ps3_kbm_is_hid_down(0x42);
	bool f10 = ps3_kbm_is_hid_down(0x43);
	bool f11 = ps3_kbm_is_hid_down(0x44);
	bool f12 = ps3_kbm_is_hid_down(0x45);

	if (f5 && !pf5) {
		s_time_mode = (s_time_mode + 1) % 3;
		if (s_time_mode == 0) { CTimer::SetTimeScale(1.0f); PS3_ShowToast("PC SPEED: NORMAL (1.0x)"); }
		else if (s_time_mode == 1) { CTimer::SetTimeScale(0.5f); PS3_ShowToast("PC BULLET-TIME: SLOW-MO (0.5x)"); }
		else { CTimer::SetTimeScale(1.5f); PS3_ShowToast("PC TURBO: FAST (1.5x)"); }
	}
	if (f8 && !pf8) {
		FrontEndMenuManager.m_PrefsFrameLimiter = !FrontEndMenuManager.m_PrefsFrameLimiter;
		PS3_ShowToast(FrontEndMenuManager.m_PrefsFrameLimiter ? "PC FPS: 30 FPS LIMITER ON" : "PC FPS: 60 FPS UNLOCKED");
	}
#ifdef FREE_CAM
	if (f9 && !pf9) {
		TheCamera.bFreeCam = !TheCamera.bFreeCam;
		PS3_ShowToast(TheCamera.bFreeCam ? "PC 360 FREE-CAM: ON" : "PC 360 FREE-CAM: OFF");
	}
#endif
	if (f10 && !pf10) {
		CPlayerPed *p = FindPlayerPed();
		if (p) {
			p->m_fHealth = 100.0f;
			p->m_fArmour = 100.0f;
			p->SetWantedLevel(0);
		}
		CVehicle *v = FindPlayerVehicle();
		if (v) v->m_fHealth = 1000.0f;
		PS3_ShowToast("PC TRAINER: FULL HP + ARMOR + CAR FIXED + 0 STARS");
	}
	if (f11 && !pf11) {
		static const char *kWNames[4] = { "SUNNY", "CLOUDY", "RAINY", "FOGGY" };
		s_weather = (s_weather + 1) % 4;
		CWeather::ForceWeatherNow(s_weather);
		char msg[64];
		snprintf(msg, sizeof(msg), "PC WEATHER: %s", kWNames[s_weather]);
		PS3_ShowToast(msg);
	}
	if (f12 && !pf12) {
		uint8 nh = (CClock::GetHours() + 2) % 24;
		CClock::SetGameClock(nh, 0);
		char msg[64];
		snprintf(msg, sizeof(msg), "PC CLOCK: %02d:00", (int)nh);
		PS3_ShowToast(msg);
	}


	// --- PC Modder God-Mode Suite (Ins / Home / PgUp / PgDn / End / Del) ---
	static bool s_god_mode = false;
	static bool s_never_wanted = false;
	static bool p_ins = false, p_home = false, p_pgdn = false, p_end = false, p_del = false;

	bool k_ins  = ps3_kbm_is_hid_down(0x49); // Insert
	bool k_home = ps3_kbm_is_hid_down(0x4A); // Home
	bool k_pgup = ps3_kbm_is_hid_down(0x4B); // Page Up (Hold = Nitro)
	bool k_del  = ps3_kbm_is_hid_down(0x4C); // Delete
	bool k_end  = ps3_kbm_is_hid_down(0x4D); // End
	bool k_pgdn = ps3_kbm_is_hid_down(0x4E); // Page Down

	if (k_ins && !p_ins) {
		s_god_mode = !s_god_mode;
		PS3_ShowToast(s_god_mode ? "PC GOD MODE: ON (INVINCIBLE)" : "PC GOD MODE: OFF");
	}
	if (k_home && !p_home) {
		s_never_wanted = !s_never_wanted;
		PS3_ShowToast(s_never_wanted ? "PC NEVER WANTED: ON (COPS OFF)" : "PC NEVER WANTED: OFF");
	}

	CPlayerPed *gp = FindPlayerPed();
	CVehicle *gv = FindPlayerVehicle();

	if (s_god_mode) {
		if (gp) { gp->m_fHealth = 100.0f; gp->m_fArmour = 100.0f; }
		if (gv) gv->m_fHealth = 1000.0f;
	}
	if (s_never_wanted && gp) {
		gp->SetWantedLevel(0);
	}

	// Page Up (Hold): Supercar Nitro Boost in vehicle
	if (k_pgup && gv) {
		CVector fwd = gv->GetForward();
		gv->m_vecMoveSpeed += fwd * 0.045f;
		float spd = gv->m_vecMoveSpeed.Magnitude();
		if (spd > 1.85f) {
			gv->m_vecMoveSpeed *= (1.85f / spd);
		}
	}

	// Page Down (Tap): Super Jump on foot / Car Bunny Hop
	if (k_pgdn && !p_pgdn) {
		if (gv) {
			gv->m_vecMoveSpeed.z += 0.35f;
			PS3_ShowToast("PC CAR HYDRAULIC JUMP!");
		} else if (gp) {
			gp->m_vecMoveSpeed.z += 0.42f;
			PS3_ShowToast("PC SUPER JUMP!");
		}
	}

	// End (Tap): Max Ammo Refill for current weapon
	if (k_end && !p_end && gp) {
		CWeapon *w = gp->GetWeapon();
		if (w && w->m_eWeaponType != WEAPONTYPE_UNARMED) {
			w->m_nAmmoTotal = 9999;
			PS3_ShowToast("PC AMMO REFILLED (9999)");
		}
	}

	// Delete (Tap): Instant Car Repair + Emergency Stop + Upright Flip
	if (k_del && !p_del && gv) {
		gv->m_fHealth = 1000.0f;
		gv->m_vecMoveSpeed = CVector(0.0f, 0.0f, 0.15f);
		CVector fdir = gv->GetForward();
		gv->SetHeading(atan2f(-fdir.x, fdir.y));
		PS3_ShowToast("PC CAR REPAIRED & FLIPPED UPRIGHT");
	}

	p_ins = k_ins; p_home = k_home; p_pgdn = k_pgdn; p_end = k_end; p_del = k_del;


	// --- PC Alt+ Hotkeys: Alt+F (FPS/Speedo), Alt+T (Waypoint Teleport), Alt+W (Weapons), Alt+1..5 (Car Spawner) ---
	static bool pa_f = false, pa_t = false, pa_w = false;
	static bool pa_1 = false, pa_2 = false, pa_3 = false, pa_4 = false, pa_5 = false;
	bool lalt = ps3_kbm_is_lalt_down();
	bool ka_f = lalt && ps3_kbm_is_hid_down(0x09); // Alt+F
	bool ka_t = lalt && ps3_kbm_is_hid_down(0x17); // Alt+T
	bool ka_w = lalt && ps3_kbm_is_hid_down(0x1A); // Alt+W
	bool ka_1 = lalt && ps3_kbm_is_hid_down(0x1E); // Alt+1 Infernus
	bool ka_2 = lalt && ps3_kbm_is_hid_down(0x1F); // Alt+2 Rhino Tank
	bool ka_3 = lalt && ps3_kbm_is_hid_down(0x20); // Alt+3 PCJ-600
	bool ka_4 = lalt && ps3_kbm_is_hid_down(0x21); // Alt+4 Cheetah
	bool ka_5 = lalt && ps3_kbm_is_hid_down(0x22); // Alt+5 Hunter Heli

	if (ka_f && !pa_f) {
		gPS3ShowPcOverlay = !gPS3ShowPcOverlay;
		PS3_ShowToast(gPS3ShowPcOverlay ? "PC FPS + SPEEDOMETER: ON" : "PC FPS + SPEEDOMETER: OFF");
	}
#ifdef MAP_ENHANCEMENTS
	if (ka_t && !pa_t) {
		if (CRadar::TargetMarkerId != -1) {
			CVector tpos = CRadar::TargetMarkerPos;
			tpos.z = CWorld::FindGroundZForCoord(tpos.x, tpos.y) + 2.0f;
			CStreaming::LoadScene(tpos);
			tpos.z = CWorld::FindGroundZForCoord(tpos.x, tpos.y) + 2.0f;
			if (gv) {
				gv->Teleport(tpos);
				gv->m_vecMoveSpeed = CVector(0.0f, 0.0f, 0.0f);
			} else if (gp) {
				gp->Teleport(tpos);
				gp->m_vecMoveSpeed = CVector(0.0f, 0.0f, 0.0f);
			}
			PS3_ShowToast("PC TELEPORTED TO WAYPOINT!");
		} else {
			PS3_ShowToast("RIGHT-CLICK MAP TO SET WAYPOINT FIRST");
		}
	}
#endif
	if (ka_w && !pa_w) { WeaponCheat(); PS3_ShowToast("PC FULL WEAPON LOADOUT GIVEN!"); }
	if (ka_1 && !pa_1) { PS3_SpawnVehicle(MI_INFERNUS); PS3_ShowToast("PC SPAWNED: INFERNUS"); }
	if (ka_2 && !pa_2) { PS3_SpawnVehicle(MI_RHINO);    PS3_ShowToast("PC SPAWNED: RHINO TANK"); }
	if (ka_3 && !pa_3) { PS3_SpawnVehicle(MI_BANSHEE);  PS3_ShowToast("PC SPAWNED: BANSHEE"); }
	if (ka_4 && !pa_4) { PS3_SpawnVehicle(MI_CHEETAH);  PS3_ShowToast("PC SPAWNED: CHEETAH"); }
	if (ka_5 && !pa_5) { PS3_SpawnVehicle(MI_DODO);     PS3_ShowToast("PC SPAWNED: DODO PLANE"); }

	pa_f = ka_f; pa_t = ka_t; pa_w = ka_w;
	pa_1 = ka_1; pa_2 = ka_2; pa_3 = ka_3; pa_4 = ka_4; pa_5 = ka_5;

	pf5 = f5; pf8 = f8; pf9 = f9; pf10 = f10; pf11 = f11; pf12 = f12;
}

void
PS3_PadPoll(void)
{
	ReadPad();

	buttons[GLFW_GAMEPAD_BUTTON_A] = data.BTN_CROSS;
	buttons[GLFW_GAMEPAD_BUTTON_B] = data.BTN_CIRCLE;
	buttons[GLFW_GAMEPAD_BUTTON_X] = data.BTN_SQUARE;
	buttons[GLFW_GAMEPAD_BUTTON_Y] = data.BTN_TRIANGLE;
	buttons[GLFW_GAMEPAD_BUTTON_LEFT_BUMPER] = data.BTN_L1;
	buttons[GLFW_GAMEPAD_BUTTON_RIGHT_BUMPER] = data.BTN_R1;
	buttons[GLFW_GAMEPAD_BUTTON_BACK] = data.BTN_SELECT;
	buttons[GLFW_GAMEPAD_BUTTON_START] = data.BTN_START;
	buttons[GLFW_GAMEPAD_BUTTON_GUIDE] = 0;
	buttons[GLFW_GAMEPAD_BUTTON_LEFT_THUMB] = data.BTN_L3;
	buttons[GLFW_GAMEPAD_BUTTON_RIGHT_THUMB] = data.BTN_R3;
	buttons[GLFW_GAMEPAD_BUTTON_DPAD_UP] = data.BTN_UP;
	buttons[GLFW_GAMEPAD_BUTTON_DPAD_RIGHT] = data.BTN_RIGHT;
	buttons[GLFW_GAMEPAD_BUTTON_DPAD_DOWN] = data.BTN_DOWN;
	buttons[GLFW_GAMEPAD_BUTTON_DPAD_LEFT] = data.BTN_LEFT;

	axes[GLFW_GAMEPAD_AXIS_LEFT_X] = Stick(data.ANA_L_H);
	axes[GLFW_GAMEPAD_AXIS_LEFT_Y] = Stick(data.ANA_L_V);
	axes[GLFW_GAMEPAD_AXIS_RIGHT_X] = Stick(data.ANA_R_H);
	axes[GLFW_GAMEPAD_AXIS_RIGHT_Y] = Stick(data.ANA_R_V);
	axes[GLFW_GAMEPAD_AXIS_LEFT_TRIGGER] = Trigger(data.BTN_L2, data.PRE_L2);
	axes[GLFW_GAMEPAD_AXIS_RIGHT_TRIGGER] = Trigger(data.BTN_R2, data.PRE_R2);

	pressure[1] = data.PRE_CIRCLE;
	pressure[2] = data.PRE_CROSS;
	pressure[3] = data.PRE_SQUARE;
	pressure[4] = data.PRE_TRIANGLE;
	pressure[5] = data.PRE_L2;
	pressure[6] = data.PRE_R2;
	pressure[7] = data.PRE_L1;
	pressure[8] = data.PRE_R1;
	pressure[13] = data.PRE_UP;
	pressure[14] = data.PRE_RIGHT;
	pressure[15] = data.PRE_DOWN;
	pressure[16] = data.PRE_LEFT;

	// --- USB Keyboard + Mouse (ps3_kbm) ---
	if (g_kbm_inited) {
		bool in_menu = FrontEndMenuManager.m_bMenuActive;
		CPlayerPed *player = FindPlayerPed();
		bool in_vehicle = (player && player->InVehicle());

		int cam_mode = TheCamera.Cams[TheCamera.ActiveCam].Mode;
		bool in_1st_aim = (cam_mode == CCam::MODE_SNIPER ||
		                   cam_mode == CCam::MODE_M16_1STPERSON ||
		                   cam_mode == CCam::MODE_ROCKETLAUNCHER);

		bool allow_rmb_aim = true;
		if (player && !in_vehicle) {
			eWeaponType wtype = player->GetWeapon()->m_eWeaponType;
			if (wtype == WEAPONTYPE_SNIPERRIFLE ||
			    wtype == WEAPONTYPE_M16 ||
			    wtype == WEAPONTYPE_ROCKETLAUNCHER) {
				allow_rmb_aim = true;
			}
		}

		ps3_kbm_update(in_menu, in_vehicle, in_1st_aim, allow_rmb_aim, &g_kbm_state);
		PS3_ForwardNumpadEvents(g_kbm_state);
		PS3_ProcessPCHotkeys();

		if (g_kbm_state.cheat_count > 0) {
			CPad *pad0 = CPad::GetPad(0);
			if (pad0) {
				for (int i = 0; i < g_kbm_state.cheat_count; i++)
					pad0->AddToPCCheatString(g_kbm_state.cheat_chars[i]);
			}
		}

		g_virtual_cursor_x += (double)g_kbm_state.mouse_dx;
		g_virtual_cursor_y += (double)g_kbm_state.mouse_dy;
		if (in_menu) {
			int32 mx = FrontEndMenuManager.m_nMouseTempPosX + (int32)(g_kbm_state.mouse_dx * 2.0f);
			int32 my = FrontEndMenuManager.m_nMouseTempPosY + (int32)(g_kbm_state.mouse_dy * 2.0f);
			if (mx < 0) mx = 0;
			if (my < 0) my = 0;
			if (mx > SCREEN_WIDTH) mx = SCREEN_WIDTH;
			if (my > SCREEN_HEIGHT) my = SCREEN_HEIGHT;
			FrontEndMenuManager.m_nMouseTempPosX = mx;
			FrontEndMenuManager.m_nMouseTempPosY = my;
			g_virtual_cursor_x = (double)mx;
			g_virtual_cursor_y = (double)my;
		}
		// Properly shift OldMouseControllerState -> NewMouseControllerState so Redefine Controls
		// & Get*MouseJustDown() accept LMB/RMB/MMB/Wheel Up/Down cleanly on PS3!
		CPad::OldMouseControllerState = CPad::NewMouseControllerState;
		CPad::NewMouseControllerState.Clear();
		CPad::NewMouseControllerState.x = g_kbm_state.mouse_dx;
		CPad::NewMouseControllerState.y = g_kbm_state.mouse_dy;
		CPad::NewMouseControllerState.LMB = g_kbm_state.mouse_lmb;
		CPad::NewMouseControllerState.RMB = g_kbm_state.mouse_rmb;
		CPad::NewMouseControllerState.MMB = g_kbm_state.mouse_mmb;
		CPad::NewMouseControllerState.WHEELUP = (g_kbm_state.mouse_wheel > 0);
		CPad::NewMouseControllerState.WHEELDN = (g_kbm_state.mouse_wheel < 0);

		if (g_kbm_state.active) {
			if (g_kbm_state.lx != 0) axes[GLFW_GAMEPAD_AXIS_LEFT_X] = KbmStick(g_kbm_state.lx);
			if (g_kbm_state.ly != 0) axes[GLFW_GAMEPAD_AXIS_LEFT_Y] = KbmStick(g_kbm_state.ly);
			if (g_kbm_state.rx != 0) axes[GLFW_GAMEPAD_AXIS_RIGHT_X] = KbmStick(g_kbm_state.rx);
			if (g_kbm_state.ry != 0) axes[GLFW_GAMEPAD_AXIS_RIGHT_Y] = KbmStick(g_kbm_state.ry);

			if (g_kbm_state.cross)      { buttons[GLFW_GAMEPAD_BUTTON_A] = 1; pressure[2] = 255; }
			if (g_kbm_state.circle)     { buttons[GLFW_GAMEPAD_BUTTON_B] = 1; pressure[1] = 255; }
			if (g_kbm_state.square)     { buttons[GLFW_GAMEPAD_BUTTON_X] = 1; pressure[3] = 255; }
			if (g_kbm_state.triangle)   { buttons[GLFW_GAMEPAD_BUTTON_Y] = 1; pressure[4] = 255; }

			if (g_kbm_state.l1)         { buttons[GLFW_GAMEPAD_BUTTON_LEFT_BUMPER] = 1; pressure[7] = 255; }
			if (g_kbm_state.r1)         { buttons[GLFW_GAMEPAD_BUTTON_RIGHT_BUMPER] = 1; pressure[8] = 255; }
			if (g_kbm_state.l2)         { axes[GLFW_GAMEPAD_AXIS_LEFT_TRIGGER] = 1.0f; pressure[5] = 255; }
			if (g_kbm_state.r2)         { axes[GLFW_GAMEPAD_AXIS_RIGHT_TRIGGER] = 1.0f; pressure[6] = 255; }
			if (g_kbm_state.l3)         buttons[GLFW_GAMEPAD_BUTTON_LEFT_THUMB] = 1;
			if (g_kbm_state.r3)         buttons[GLFW_GAMEPAD_BUTTON_RIGHT_THUMB] = 1;

			if (g_kbm_state.start)      buttons[GLFW_GAMEPAD_BUTTON_START] = 1;
			if (g_kbm_state.select)     buttons[GLFW_GAMEPAD_BUTTON_BACK] = 1;

			if (g_kbm_state.dpad_up)    { buttons[GLFW_GAMEPAD_BUTTON_DPAD_UP] = 1; pressure[13] = 255; }
			if (g_kbm_state.dpad_right) { buttons[GLFW_GAMEPAD_BUTTON_DPAD_RIGHT] = 1; pressure[14] = 255; }
			if (g_kbm_state.dpad_down)  { buttons[GLFW_GAMEPAD_BUTTON_DPAD_DOWN] = 1; pressure[15] = 255; }
			if (g_kbm_state.dpad_left)  { buttons[GLFW_GAMEPAD_BUTTON_DPAD_LEFT] = 1; pressure[16] = 255; }
		}
	}
}

int
PS3_PadPressure(int button)
{
	if (button < 1 || button > 16 || pressure[button] == 0)
		return 255;
	int p = pressure[button] * 255 / 224;
	return p > 255 ? 255 : p;
}

unsigned
PS3_PadButtons(void)
{
	unsigned m = 0;
	for (int i = 0; i < (int)(sizeof(buttons) / sizeof(buttons[0])); i++)
		if (buttons[i])
			m |= 1u << i;
	return m;
}

// ---- GLFW ---------------------------------------------------------------------

void
glfwGetCursorPos(GLFWwindow *window, double *xpos, double *ypos)
{
	(void)window;
	if (xpos) *xpos = g_virtual_cursor_x;
	if (ypos) *ypos = g_virtual_cursor_y;
}

void
glfwSetCursorPos(GLFWwindow *window, double xpos, double ypos)
{
	(void)window;
	g_virtual_cursor_x = xpos;
	g_virtual_cursor_y = ypos;
}

int
glfwGetMouseButton(GLFWwindow *window, int button)
{
	(void)window;
	if (button == GLFW_MOUSE_BUTTON_LEFT)   return g_kbm_state.mouse_lmb ? GLFW_PRESS : GLFW_RELEASE;
	if (button == GLFW_MOUSE_BUTTON_RIGHT)  return g_kbm_state.mouse_rmb ? GLFW_PRESS : GLFW_RELEASE;
	if (button == GLFW_MOUSE_BUTTON_MIDDLE) return g_kbm_state.mouse_mmb ? GLFW_PRESS : GLFW_RELEASE;
	return GLFW_RELEASE;
}

int
glfwGetKey(GLFWwindow *window, int key)
{
	(void)window; (void)key;
	return GLFW_RELEASE;
}

void
glfwSetInputMode(GLFWwindow *window, int mode, int value)
{
	(void)window; (void)mode; (void)value;
}

int
glfwJoystickPresent(int jid)
{
	return jid == GLFW_JOYSTICK_1 && initialized;
}

int
glfwJoystickIsGamepad(int jid)
{
	return glfwJoystickPresent(jid);
}

const char*
glfwGetJoystickName(int jid)
{
	return glfwJoystickPresent(jid) ? "DUALSHOCK 3" : nil;
}

const unsigned char*
glfwGetJoystickButtons(int jid, int *count)
{
	if (count)
		*count = glfwJoystickPresent(jid) ? 15 : 0;
	return buttons;
}

const float*
glfwGetJoystickAxes(int jid, int *count)
{
	if (count)
		*count = glfwJoystickPresent(jid) ? 6 : 0;
	return axes;
}

int
glfwGetGamepadState(int jid, GLFWgamepadstate *state)
{
	if (!glfwJoystickPresent(jid))
		return 0;
	memcpy(state->buttons, buttons, sizeof(state->buttons));
	memcpy(state->axes, axes, sizeof(state->axes));
	return 1;
}

// ---- vibration ----------------------------------------------------------------

void
PS3_PadRumble(int large)
{
	static int last = -1, lastPort = -1;
	static u64 lastSend;
	if (large < 0) large = 0;
	if (large > 255) large = 255;
	if (!initialized || !connected || port < 0) {
		last = -1;
		return;
	}
	u64 now = sysGetSystemTime() / 1000;
	if (large == last && port == lastPort && (large == 0 || now - lastSend < 500))
		return;
	padActParam act;
	memset(&act, 0, sizeof(act));
	act.small_motor = 0;
	act.large_motor = (u8)large;
	s32 r = (s32)ioPadSetActDirect(port, &act);
	static int logged;
	if (((large != 0) != (last > 0) && logged < 40) || (r != 0 && logged < 40)) {
		logged++;
		PS3_Logf("[pad] vibration %s (%d) on port %d: ioPadSetActDirect = 0x%x, pad capability 0x%x (vibration %s)",
		         large ? "on" : "off", large, port, (unsigned)r, (unsigned)info.device_capability[port],
		         info.device_capability[port] & 0x10 ? "yes" : "no");
	}
	last = large;
	lastPort = port;
	lastSend = now;
}
