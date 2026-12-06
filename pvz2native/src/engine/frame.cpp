/* One frame of the game.
 *
 * Native_onDrawFrame is the whole steady state: it drains the AndroidAppEvent
 * list, ticks LawnApp::Update and draws. The host, not this layer, owns the
 * loop -- SDL has to pump its message queue and swap buffers between frames,
 * which is impossible while one call runs the boot and hundreds of frames to
 * completion (the window would never pump and Windows would mark it
 * "Not responding"). */

#include <pvz2native/engine/engine.h>

#include <cstdio>
#include <cstring>

#include <pvz2native/config.h>
#include <pvz2native/dependencies/dependency.h>
#include <pvz2native/game/symbols.h>
#include <pvz2native/runtime/dynarmic_config.h>
#include <pvz2native/surface.h>

namespace pvz2native {
namespace engine {
namespace {

std::uint32_t read_guest32(const pvz2_elf_image_t *img, std::uint32_t addr) {
    std::uint32_t v = 0;
    if ((std::uint64_t)addr + 4 <= img->mem_size) std::memcpy(&v, &img->mem[addr], 4);
    return v;
}

/* PVZHotUIGameState's state table, new in 9.9.x: 26 StateDefs of 88 bytes at
 * object+8, indexed by the state id, whose first word IS that id. Finding the
 * object answers "which front-end state are we in", which is otherwise
 * invisible from outside. Several other state tables in this engine (zombies,
 * widgets) use the same 88-byte shape, so the search anchors on the heap copy of
 * state 3's name ("GAME_AgeGate") and then confirms the id sequence. Returns the
 * object address, 0 when the machine is not in memory (yet). */
std::uint32_t find_game_state_machine(const pvz2_elf_image_t *img) {
    static const char needle[] = "GAME_AgeGate";
    const std::size_t nlen = sizeof(needle) - 1;
    if (img->mem_size <= nlen + 0x02000000ull) return 0;
    const std::uint64_t name_off = 3ull * 88ull + 84ull; /* state 3's name slot */
    for (std::uint64_t a = 0x00100000ull; a + 4ull < img->mem_size; a += 4ull) {
        const std::uint32_t w = read_guest32(img, (std::uint32_t)a);
        if (w < 0x02000000u || (std::uint64_t)w + nlen > img->mem_size) continue;
        if (std::memcmp(&img->mem[w], needle, nlen) != 0) continue;
        if (a < name_off + 8ull) continue;
        const std::uint32_t object = (std::uint32_t)(a - name_off - 8ull);
        bool ok = true;
        for (int i = 0; i < 26; ++i) {
            if (read_guest32(img, object + 8 + (std::uint32_t)i * 88u) != (std::uint32_t)i) {
                ok = false;
                break;
            }
        }
        if (ok) return object;
    }
    return 0;
}

/* [game] skip_identity_check -- see config.h.
 *
 * The 9.9.x front end gets stuck twice on a machine with no network:
 *
 *  - GAME_AgeGate (3): the player answers the age gate, the dialog closes, and
 *    the state machine stays on it forever because the accept handler's consent
 *    round-trip never reports back. "The dialog closed" is visible in the draw
 *    count -- the modal screen issues ~21 draw calls per frame where the empty
 *    background issues a handful -- so a short run of quiet frames means the
 *    player has answered and the front end can be moved on.
 *  - GAME_IdentityManagement (4/5) and GAME_AppTracking (6): these wait for the
 *    Glu identity/personalization handshake, which also needs the network.
 *
 * Either way the fix is the same: SetState(GAME_MainMenu). The machine then
 * continues into the tutorial/world on its own -- verified into GAME_Game with
 * a playable lawn.
 */
void skip_front_end_stall(pvz2_elf_image_t *img, int index) {
    if (pvz2_config()->skip_identity_check == 0) return;
    if (sym().native.game_state_set == 0) return; /* no such machine in this build */

    static std::uint32_t machine = 0;
    static int last_scan = -100000;
    static bool gave_up = false;
    static bool jumped = false;
    static int quiet_frames = 0;

    if (jumped || gave_up) return;

    if (machine == 0) {
        /* The sweep is expensive (a few hundred MB), so only try it once every
         * couple of seconds, and give up after a minute on builds that never
         * create the machine. */
        if (index - last_scan < 120) return;
        last_scan = index;
        machine = find_game_state_machine(img);
        if (machine == 0) {
            if (index > 3600) gave_up = true;
            return;
        }
        std::printf("pvz2: [state] front end state machine at 0x%08x\n", machine);
    }

    const std::uint32_t current = read_guest32(img, machine + 2308);

    bool answered = false;
    static bool dialog_seen = false;
    if (current == 3) {
        const unsigned draws = pvz2_gfx_frame_draws();
        if (draws >= 10u) {
            /* The age gate dialog is on screen. Only once it has actually been
             * shown can "the screen went quiet again" mean the player answered:
             * the state is entered a few frames before the dialog is built, and
             * that gap would otherwise be mistaken for the answer. */
            dialog_seen = true;
            quiet_frames = 0;
        } else if (dialog_seen && draws <= 6u) {
            if (++quiet_frames >= 20) answered = true;
        } else {
            quiet_frames = 0;
        }
    }
    if (!answered && current != 4 && current != 5 && current != 6) return;

    std::printf("pvz2: [state] front end stalled in state %u -- switching to GAME_MainMenu\n",
                current);
    jumped = true;
    /* Leave the gate state first so its exit callback tears the dialog down,
     * then enter the menu: jumping straight to GAME_Game works around the gate
     * but skips the menu's set-up and the engine faults shortly after. */
    const std::uint32_t leave[2] = {machine, 4u /* GAME_IdentityManagement */};
    call_guest_between_frames_n(img->so_base + sym().native.game_state_set, leave, 2);
    const std::uint32_t enter[2] = {machine, 9u /* GAME_MainMenu */};
    call_guest_between_frames_n(img->so_base + sym().native.game_state_set, enter, 2);
}

}  // namespace

void draw_frame(pvz2_elf_image_t *img, GuestRuntime *rt, int index) {
    char label[64];

    /* Deliver queued lifecycle events BEFORE drawing, when the version has a
     * separate native for it -- see GameSymbols::native.pump_message_queue.
     * The lifecycle natives only ENQUEUE (applicationDidBecomeActive builds a
     * message and hands it to a mutex-guarded ring buffer), so without this the
     * engine never learns it is in the foreground and every frame draws
     * nothing. Java calls both per frame; the order matters, because a frame
     * should act on the events that preceded it. */
    if (sym().native.pump_message_queue != 0) {
        std::snprintf(label, sizeof(label), "PumpMessageQueue[%d]", index);
        runtime::run_at_offset(img, rt, label, sym().native.pump_message_queue, {}, true);
    }

    pvz2_gfx_reset_frame_draws();
    std::snprintf(label, sizeof(label), "Native_onDrawFrame[%d]", index);
    runtime::run_at_offset(img, rt, label, sym().native.on_draw_frame, {}, true);

    skip_front_end_stall(img, index);
}

}  // namespace engine
}  // namespace pvz2native
