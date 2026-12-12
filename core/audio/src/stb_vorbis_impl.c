// stb_vorbis implementation — compiled as C
#include <stb_vorbis.c>

// A packet read at a page boundary can return clean EOF even if the file
// ended before Vorbis marked an end-of-stream page.
int pulp_vorbis_reached_eos(const stb_vorbis* decoder)
{
    return (decoder->page_flag & PAGEFLAG_last_page) != 0;
}
