#pragma once
// Just enough sdkconfig for audio.c on the host (the Kconfig defaults apply).
#define CONFIG_FREERTOS_HZ 100
#define CONFIG_SOLANA_AUDIO_RESERVE_INTERNAL_KB 32
#define CONFIG_SOLANA_AUDIO_REC_SINGLE_BLOCK 1
#define CONFIG_SOLANA_AUDIO_REC_PATCH_S 3          // the real default is 30; the header test waits 4.5 s
