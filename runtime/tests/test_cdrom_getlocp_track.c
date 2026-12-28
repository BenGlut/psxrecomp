/* GetlocP names the track and index under the head, playing or stopped. A
 * game that seeks into an audio track's pregap waits for that answer (index 0)
 * before it sends Play. */
#define main fifo_baseline_main
#include "test_cdrom_sector_fifo.c"
#undef main

static void getlocp(int lba, int playing, int track, int index, int rel) {
    int m, s, f;
    cdda_playing = playing;
    if (playing) {
        cdda_track = track;
        cdda_lba = (uint32_t)lba;
    } else {
        lba_to_msf(lba, 150, &read_min, &read_sec, &read_sect);
    }
    response_clear();
    ack();
    exec_command(0x11);
    CHECK(irq_flag == CDIRQ_ACK && response_count == 8);
    CHECK(response_fifo[0] == bin_to_bcd(track));
    CHECK(response_fifo[1] == bin_to_bcd(index));
    lba_to_msf(rel, 0, &m, &s, &f);
    CHECK(response_fifo[2] == bin_to_bcd(m) && response_fifo[3] == bin_to_bcd(s) &&
          response_fifo[4] == bin_to_bcd(f));
    lba_to_msf(lba, 150, &m, &s, &f);
    CHECK(response_fifo[5] == bin_to_bcd(m) && response_fifo[6] == bin_to_bcd(s) &&
          response_fifo[7] == bin_to_bcd(f));
    response_clear();
    ack();
}

int main(void) {
    setup();
    test_track_count = 3;
    test_track_pregap[2] = 146011; test_track_start[2] = 146161;
    test_track_pregap[3] = 160000; test_track_start[3] = 160150;
    getlocp(100, 0, 1, 1, 100);       /* data track: as before */
    getlocp(146100, 0, 2, 0, 61);     /* stopped in the pregap: counts down */
    getlocp(146161, 0, 2, 1, 0);
    getlocp(160200, 0, 3, 1, 50);
    getlocp(146100, 1, 2, 0, 61);     /* playing through the pregap */
    getlocp(146200, 1, 2, 1, 39);
    puts("PASS: GetlocP track and index, stopped and playing");
    return 0;
}
