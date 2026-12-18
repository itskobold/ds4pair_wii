#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <gccore.h>
#include <wiiuse/wpad.h>
#include <bte/bte.h>
#include <bte/bd_addr.h>
#include <fat.h>
#include "utils.h"

/* The buttons newly pressed on every controller there is, as Wii Remote buttons:
 * all four Wii Remotes (so a DS4 that fakemote made player 2 counts too), their
 * Classic Controllers (a DS4 in fakemote's Classic Controller mode) and the
 * GameCube controllers. Buttons with no Wii Remote meaning are left in, so that
 * "any other button" still sees them. */
static u32 buttons_down(void)
{
	u32 down = 0;

	WPAD_ScanPads();
	for (int chan = 0; chan < WPAD_MAX_WIIMOTES; chan++)
		down |= WPAD_ButtonsDown(chan);
	/* Classic Controller: B is Cross on a DS4, A is Circle */
	if (down & (WPAD_CLASSIC_BUTTON_A | WPAD_CLASSIC_BUTTON_B))
		down |= WPAD_BUTTON_A;
	if (down & WPAD_CLASSIC_BUTTON_X) /* Triangle */
		down |= WPAD_BUTTON_1;
	if (down & WPAD_CLASSIC_BUTTON_Y) /* Square */
		down |= WPAD_BUTTON_2;
	if (down & WPAD_CLASSIC_BUTTON_HOME) /* PS */
		down |= WPAD_BUTTON_HOME;

	PAD_ScanPads();
	for (int chan = 0; chan < PAD_CHANMAX; chan++) {
		u16 gc = PAD_ButtonsDown(chan);
		if (!gc)
			continue;
		if (gc & PAD_BUTTON_A)
			down |= WPAD_BUTTON_A;
		if (gc & PAD_BUTTON_Y)
			down |= WPAD_BUTTON_1;
		if (gc & PAD_BUTTON_X)
			down |= WPAD_BUTTON_2;
		if (gc & PAD_BUTTON_START)
			down |= WPAD_BUTTON_HOME;
		if (gc & ~(PAD_BUTTON_A | PAD_BUTTON_Y | PAD_BUTTON_X | PAD_BUTTON_START))
			down |= WPAD_BUTTON_B; /* any other button */
	}
	return down;
}

int main(int argc, char **argv)
{
	init_stuff();
	
	printf("ds4pair Wii version by xerpi\n");
	copy_fakemote_log();
	printf("Any connected controller works: Wii Remote, DS4, Classic or GameCube.\n");
	printf("Connect a DS4 controller to the USB and press A (Cross).\n");
	printf("Press HOME (PS, or START on a GameCube controller) to exit.\n");
	printf("Press 1 (Triangle on a DS4, Y on a GameCube controller) to clear the\n");
	printf("controllers paired with this Wii.\n");
	printf("Press 2 (Square, X on a GameCube controller) to copy them to the\n");
	printf("emulated NANDs on the SD card (WiiFlow's).\n\n");
	int confirm = 0;

	while(run) {
		u32 pressed = buttons_down();
		if (confirm && pressed) {
			confirm = 0;
			if (pressed & WPAD_BUTTON_1)
				clear_wii_pairings();
			else
				printf("Cancelled.\n\n");
			continue;
		}
		if (pressed & WPAD_BUTTON_1) {
			printf("This removes every Wii Remote, Balance Board and other controller paired\n");
			printf("with this Wii. Press 1 (Triangle, or Y) again to clear them, any other button\n");
			printf("to cancel.\n");
			confirm = 1;
			continue;
		}
		if (pressed & WPAD_BUTTON_2) {
			copy_pairings_to_emunands();
			continue;
		}
		if (pressed & WPAD_BUTTON_A) {
			find_and_set_mac();
		}
		if (pressed & WPAD_BUTTON_HOME) run = 0;
		VIDEO_WaitVSync();
	}

	USB_Deinitialize();
	return 0;
}
