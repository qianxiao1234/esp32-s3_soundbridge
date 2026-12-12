#define DR_FLAC_IMPLEMENTATION
#define DR_FLAC_NO_OGG
#include "dr_flac.h"

/* Without a seek table, use the actual compressed length instead of guessing
 * the compression ratio. Keep this adapter beside the private dr_flac helpers. */
drflac_bool32 flac_http_seek(drflac *flac, drflac_uint64 frame, drflac_uint64 bytes)
{
    const drflac_uint64 first = flac->firstFLACFramePosInBytes;
    const drflac_uint64 total = flac->totalPCMFrameCount;
    if (flac->seekpointCount || !total || frame >= total || bytes <= first ||
        bytes > 0x7fffffff || total > 0xffffffff || !frame) {
        return drflac_seek_to_pcm_frame(flac, frame);
    }

    const drflac_uint64 span = bytes - first;
    const drflac_uint64 margin = (drflac_uint64)flac->maxBlockSizeInPCMFrames * 2;
    drflac_uint64 pos = first + span * frame / total;
    for (unsigned attempt = 0; attempt < 4; ++attempt) {
        /* On a rejected first Range, the decoder cache and old connection are intact. */
        if (!drflac__seek_to_byte(&flac->bs, pos)) {
            if (attempt == 0) return DRFLAC_FALSE;
            break;
        }
        DRFLAC_ZERO_MEMORY(&flac->currentFLACFrame, sizeof(flac->currentFLACFrame));
        if (!drflac__read_and_decode_next_flac_frame_for_seek(flac)) break;
        drflac__get_pcm_frame_range_of_current_flac_frame(flac, &flac->currentPCMFrame, NULL);
        const drflac_uint64 found = flac->currentPCMFrame;
        if (found >= total) break;
        if (found <= frame && frame - found <= flac->sampleRate / 2) {
            drflac_uint64 skip = frame - found;
            if (drflac__seek_forward_by_pcm_frames(flac, skip) == skip) return DRFLAC_TRUE;
            break;
        }
        /* Land just before the target so a short sequential decode finishes it. */
        const drflac_uint64 aim = frame > margin ? frame - margin : 0;
        drflac_uint64 next;
        if (found > aim) {
            drflac_uint64 back = span * (found - aim) / total;
            next = back >= pos - first ? first : pos - back;
        } else {
            next = pos + span * (aim - found) / total;
        }
        if (next == pos || next >= bytes) break;
        pos = next;
    }
    if (!drflac__seek_to_first_frame(flac)) return DRFLAC_FALSE;
    return drflac_seek_to_pcm_frame(flac, frame);
}
