#pragma once

namespace va {
namespace audio {

/** Settings of PlaybackReference; every field has a default. */
struct PlaybackReferenceOptions {
    /** Played audio kept while nobody reads it; older audio is dropped. At least 100. */
    int longestUnreadMs = 2000;
    /** How often played audio that is always late is dropped, and the two clocks are compared. */
    int clockCheckMs = 2000;
    /** Played audio left waiting after a check, to bridge the two threads' timing; a check drops
     *  only when more than twice this always waited. */
    int spareMs = 2;
    /** A correction above this at one check is a device that stalled, not its clock: the clocks'
     *  measurement starts afresh. */
    int stallMs = 20;
    /** How often the clocks' difference is logged; 0: never. */
    int clockReportSeconds = 60;
};

} // namespace audio
} // namespace va
