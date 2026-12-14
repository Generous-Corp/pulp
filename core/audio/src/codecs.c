// Audio codec implementations — dr_libs and stb_vorbis
// This C file compiles the single-header implementations.

#define DR_FLAC_IMPLEMENTATION
#include <dr_flac.h>

#define DR_MP3_IMPLEMENTATION
#include <dr_mp3.h>

// dr_mp3 may recover PCM before ignoring a final partial frame. Its header
// helpers let the strict reader check frame boundaries on the same open.
drmp3_bool32 pulp_mp3_has_complete_frames(drmp3* mp3)
{
    const drmp3_uint64 saved_cursor = mp3->streamCursor;
    drmp3_int64 file_cursor;
    if (!drmp3__on_tell_stdio(mp3->pUserData, &file_cursor) || file_cursor < 0)
        return DRMP3_FALSE;
    drmp3_uint64 offset = mp3->streamStartOffset;
    drmp3_bool32 complete = mp3->streamLength != DRMP3_UINT64_MAX;
    drmp3_uint8 previous[DRMP3_HDR_SIZE] = {0};
    while (complete && offset < mp3->streamLength) {
        drmp3_uint8 header[DRMP3_HDR_SIZE];
        const drmp3_uint64 remaining = mp3->streamLength - offset;
        const size_t count = remaining < sizeof(header) ? (size_t)remaining : sizeof(header);
        if (!drmp3__on_seek_64(mp3, offset, DRMP3_SEEK_SET) ||
            drmp3__on_read_clamped(mp3, header, count) != count) {
            complete = DRMP3_FALSE;
            break;
        }
        if (count < sizeof(header)) {
            // A partial sync at a known frame boundary can be a cut header.
            complete = header[0] != 0xff || (count > 1 && (header[1] & 0xe0) != 0xe0);
            break;
        }
        if (!drmp3_hdr_valid(header)) {
            // Bytes that are not a frame header (ID3v1, APE, Lyrics3, padding)
            // end the audio once at least one frame has been seen. A valid
            // header always continues the scan, since VBR streams change
            // bitrate and padding from frame to frame.
            complete = previous[0] != 0;
            break;
        }
        const int frame_bytes = drmp3_hdr_frame_bytes(header, mp3->decoder.free_format_bytes);
        if (frame_bytes == 0 || (drmp3_uint64)(frame_bytes + drmp3_hdr_padding(header)) > remaining) {
            complete = DRMP3_FALSE;
            break;
        }
        DRMP3_COPY_MEMORY(previous, header, sizeof(previous));
        offset += (drmp3_uint64)(frame_bytes + drmp3_hdr_padding(header));
    }
    const drmp3_bool32 restored =
        drmp3__on_seek_64(mp3, (drmp3_uint64)file_cursor, DRMP3_SEEK_SET);
    mp3->streamCursor = saved_cursor;
    return restored && complete;
}
