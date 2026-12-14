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

int main(int argc, char **argv)
{
	init_stuff();
	
	printf("ds4pair Wii version by xerpi\n");
	copy_fakemote_log();
	printf("Connect a DS4 controller to the USB and press A.  Press HOME to exit.\n");
	printf("Press 1 (Triangle on a DS4) to clear the controllers paired with this Wii.\n");
	printf("Press 2 (Square) to copy them to the emulated NANDs on the SD card (WiiFlow's).\n\n");
	int confirm = 0;

	while(run) {
		WPAD_ScanPads();
		u32 pressed = WPAD_ButtonsDown(0);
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
			printf("with this Wii. Press 1 (Triangle) again to clear them, any other button\n");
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
