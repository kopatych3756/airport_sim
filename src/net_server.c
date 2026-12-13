#define _POSIX_C_SOURCE 200809L
#include "server_transport.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

Peer peers[MAX_PEERS];
static Peer *plane_peer[MAX_PLANES], *runway_peer[MAX_RUNWAYS];
static int plane_requested[MAX_PLANES], runway_ready[MAX_RUNWAYS];
static int plane_disabled[MAX_PLANES], runway_disabled[MAX_RUNWAYS];
static char disabled_watches[MAX_WATCHES][NAME_LEN];
static uint64_t sequence;
static int running, start_requested, quiet;
const char *control_token;

static void server_line(const char *format, ...) {
    if (quiet) return;
    va_list args;
    va_start(args, format);
    vdprintf(STDOUT_FILENO, format, args);
    va_end(args);
}

static void detach(Peer *peer) {
    if (peer->role == AIRCRAFT && plane_peer[peer->index] == peer)
        plane_peer[peer->index] = NULL;
    if (peer->role == RUNWAY && runway_peer[peer->index] == peer) {
        runway_peer[peer->index] = NULL;
        runway_ready[peer->index] = 0;
    }
}

void peer_drop(Peer *peer) {
    detach(peer);
    peer->broken = 1;
}

static void peer_send(Peer *peer, const char *format, ...) {
    if (peer->broken) return;
    char line[NET_LINE];
    va_list args;
    va_start(args, format);
    int length = vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    if (length < 0 || length >= NET_LINE - 1 || transport_send(peer, line)) peer_drop(peer);
}

void peer_goodbye(Peer *peer, const char *reason) {
    peer_send(peer, "BYE %s", reason);
    detach(peer);
    peer->closing = 1;
}

int peer_needs_handshake(const Peer *peer) {
    return peer->role == NONE || peer->role == CONTROL ||
           (peer->role == AIRCRAFT && !plane_requested[peer->index]) ||
           (peer->role == RUNWAY && !runway_ready[peer->index]);
}

static void publish(const char *kind, int plane, int runway, const char *line) {
    if (!kind) {
        if (*line == '\n') ++line;
        for (int i = 0; i < MAX_PEERS; ++i)
            if (peers[i].role == WATCH && !peers[i].closing && !peers[i].broken)
                peer_send(&peers[i], "SUMMARY %s", line);
        return;
    }

    ++sequence;
    if (plane >= 0 && plane_peer[plane])
        peer_send(plane_peer[plane], "EVENT %" PRIu64 " %s", sequence, line);
    if (runway >= 0 && runway_peer[runway])
        peer_send(runway_peer[runway], "EVENT %" PRIu64 " %s", sequence, line);
    if ((plane < 0 && runway < 0) || !strcmp(kind, "ASSIGN"))
        server_line("%s\n", line);
    for (int i = 0; i < MAX_PEERS; ++i)
        if (peers[i].role == WATCH && !peers[i].closing && !peers[i].broken)
            peer_send(&peers[i], "EVENT %" PRIu64 " %s", sequence, line);
}

static void plane_snapshot(Peer *peer, int i) {
    const Plane *p = &airport->planes[i];
    peer_send(peer, "AIRCRAFT %s operation=%s type=%s required=%d scheduled=%d duration=%d "
         "priority=%d emergency=%d state=%s fuel=%d burn=%d runway=%s connected=%d requested=%d enabled=%d",
         p->number, p->operation == ARRIVAL ? "ARRIVAL" : "DEPARTURE",
         airport->types[p->type_index].name, airport->types[p->type_index].required_length,
         p->request_tick, p->duration, p->priority, p->emergency, plane_state_name(p->state),
         p->fuel, p->burn, p->runway_index < 0 ? "-" : airport->runways[p->runway_index].name,
         plane_peer[i] != NULL, plane_requested[i], !plane_disabled[i]);
}

static void runway_snapshot(Peer *peer, int i) {
    const Runway *r = &airport->runways[i];
    peer_send(peer, "RUNWAY %s length=%d safety=%d closed=%d active=%s finish=%d "
         "next_free=%d completed=%d connected=%d ready=%d enabled=%d",
         r->name, r->length, r->safety, runway_closed(i),
         r->busy ? airport->planes[r->plane_index].number : "-", r->busy ? r->finish_tick : -1,
         r->next_free_tick, r->operations, runway_peer[i] != NULL, runway_ready[i], !runway_disabled[i]);
}

static void snapshot(Peer *peer) {
    peer_send(peer, "SNAPSHOT BEGIN seq=%" PRIu64 " tick=%d phase=%s",
         sequence, airport->current_tick, running ? "RUNNING" : "REGISTERING");
    peer_send(peer, "AIRPORT seed=%u max_ticks=%d delay_ms=%d emergency_fuel_ticks=%d runways=%d aircraft=%d",
         airport->seed_value, airport->max_ticks, airport->delay_ms, airport->emergency_fuel_ticks,
         airport->runway_count, airport->plane_count);
    peer_send(peer, "DISPATCHER %s assignments=%d emergency_assignments=%d", airport->dispatcher.name,
         airport->dispatcher.assignments, airport->dispatcher.emergency_assignments);
    for (int i = 0; i < airport->runway_count; ++i) runway_snapshot(peer, i);
    for (int i = 0; i < airport->plane_count; ++i) plane_snapshot(peer, i);
    if (peer->role == CONTROL) {
        for (int i = 0; i < MAX_PEERS; ++i)
            if (peers[i].role == WATCH && !peers[i].closing && !peers[i].broken)
                peer_send(peer, "WATCH %s connected=1 enabled=1", peers[i].name);
        for (int i = 0; i < MAX_WATCHES; ++i)
            if (disabled_watches[i][0])
                peer_send(peer, "WATCH %s connected=0 enabled=0", disabled_watches[i]);
    }
    peer_send(peer, "SNAPSHOT END seq=%" PRIu64, sequence);
}

static int find_actor(enum Role role, const char *name) {
    int count = role == AIRCRAFT ? airport->plane_count : airport->runway_count;
    for (int i = 0; i < count; ++i) {
        const char *candidate = role == AIRCRAFT ? airport->planes[i].number : airport->runways[i].name;
        if (!strcmp(name, candidate)) return i;
    }
    return -1;
}

static Peer *find_watch(const char *name, int *count) {
    Peer *match = NULL;
    *count = 0;
    for (int i = 0; i < MAX_PEERS; ++i) {
        Peer *p = &peers[i];
        if (p->role != WATCH || p->closing || p->broken) continue;
        ++*count;
        if (!strcmp(name, p->name)) match = p;
    }
    return match;
}

static int watch_blocked(const char *name) {
    for (int i = 0; i < MAX_WATCHES; ++i)
        if (!strcmp(name, disabled_watches[i])) return i;
    return -1;
}

static const char *register_peer(Peer *peer, char **words, int count) {
    if (count < 3 || strcmp(words[0], "HELLO") || strcmp(words[1], NET_PROTOCOL)) return "BAD_HELLO";
    enum Role role = parse_role(words[2]);
    if (role == CONTROL) {
        if (control_token ? count != 4 || strcmp(words[3], control_token)
                          : count != 3 || !peer->loopback) return "CONTROL_DENIED";
        peer->role = role;
        peer_send(peer, "WELCOME CONTROL");
        return NULL;
    }
    if (role == NONE || count != 4 || !valid_token(words[3], NAME_LEN - 1)) return "BAD_HELLO";
    const char *name = words[3];
    if (role == WATCH) {
        int watches;
        if (watch_blocked(name) >= 0) return "ADMIN_OFFLINE";
        if (find_watch(name, &watches)) return "DUPLICATE_CLIENT";
        if (watches >= MAX_WATCHES) return "WATCH_LIMIT";
    } else {
        int i = find_actor(role, name);
        if (i < 0) return "UNKNOWN_ACTOR";
        Peer **slot = role == AIRCRAFT ? &plane_peer[i] : &runway_peer[i];
        if (role == AIRCRAFT ? plane_disabled[i] : runway_disabled[i]) return "ADMIN_OFFLINE";
        if (*slot) return "DUPLICATE_CLIENT";
        *slot = peer;
        peer->index = i;
    }

    peer->role = role;
    strcpy(peer->name, name);
    peer_send(peer, "WELCOME %s %s", role_name(role), name);
    if (role == WATCH) snapshot(peer);
    if (role == AIRCRAFT) plane_snapshot(peer, peer->index);
    if (role == RUNWAY) runway_snapshot(peer, peer->index);
    server_line("CONNECTED role=%s name=%s\n", role_name(role), name);
    return NULL;
}

static const char *set_enabled(enum Role role, const char *name, int enabled) {
    Peer *target;
    if (role == WATCH) {
        int count;
        target = find_watch(name, &count);
        int blocked = watch_blocked(name);
        if (enabled && blocked >= 0) disabled_watches[blocked][0] = 0;
        if (!enabled && blocked < 0) {
            for (int i = 0; i < MAX_WATCHES; ++i) {
                if (!disabled_watches[i][0]) {
                    blocked = i;
                    break;
                }
            }
            if (blocked < 0) return "WATCH_BLOCK_LIMIT";
            strcpy(disabled_watches[blocked], name);
        }
    } else {
        int i = find_actor(role, name);
        if (i < 0) return "UNKNOWN_ACTOR";
        if (role == AIRCRAFT) {
            plane_disabled[i] = !enabled;
            target = plane_peer[i];
        } else {
            runway_disabled[i] = !enabled;
            target = runway_peer[i];
        }
    }
    if (target && !enabled) peer_goodbye(target, "ADMIN_OFFLINE");
    event("CONTROL", "role=%s name=%s enabled=%d", role_name(role), name, enabled);
    return NULL;
}

static void control(Peer *peer, char **words, int count) {
    const char *error = NULL;
    if (count == 1 && !strcmp(words[0], "STATUS")) {
        snapshot(peer);
    } else if (count == 1 && !strcmp(words[0], "START")) {
        start_requested = 1;
    } else if (count == 3 && (!strcmp(words[0], "OFF") || !strcmp(words[0], "ON"))) {
        enum Role role = parse_role(words[1]);
        if (role == NONE || role == CONTROL || !valid_token(words[2], NAME_LEN - 1)) error = "BAD_TARGET";
        else error = set_enabled(role, words[2], !strcmp(words[0], "ON"));
    } else {
        error = "BAD_COMMAND";
    }
    if (error) peer_send(peer, "RESULT ERROR %s", error);
    else peer_send(peer, "RESULT OK");
    peer_goodbye(peer, "CONTROL_COMPLETE");
}

int server_receive_line(void *context, char *line) {
    Peer *peer = context;
    char *words[5];
    int count = split_line(line, words, 5);
    const char *error = NULL;
    if (peer->role == NONE) {
        error = register_peer(peer, words, count);
    } else if (peer->role == CONTROL) {
        control(peer, words, count);
    } else if (peer->role == AIRCRAFT && count == 1 && !strcmp(words[0], "REQUEST")) {
        int i = peer->index;
        int first = !plane_requested[i];
        plane_requested[i] = 1;
        peer_send(peer, "ACK REQUEST %s", first ? "ACCEPTED" : "ALREADY_ACCEPTED");
        event("NETWORK", "aircraft=%s request=%s", peer->name, first ? "accepted" : "already_accepted");
    } else if (peer->role == RUNWAY && count == 1 && !strcmp(words[0], "READY")) {
        runway_ready[peer->index] = 1;
        peer_send(peer, "ACK READY");
        event("NETWORK", "runway=%s ready=%d", peer->name, runway_ready[peer->index]);
    } else {
        error = "BAD_COMMAND";
    }
    if (error) {
        peer_send(peer, "ERROR %s", error);
        peer_goodbye(peer, error);
    }
    return peer->closing || peer->broken;
}

void peer_disconnect(Peer *peer) {
    int was_online = peer->role == RUNWAY && runway_ready[peer->index] && !peer->closing;
    int aircraft_connected = peer->role == AIRCRAFT && !peer->closing;
    peer_drop(peer);
    if (was_online) event("NETWORK", "runway=%s ready=0 disconnected", peer->name);
    if (aircraft_connected) event("NETWORK", "aircraft=%s disconnected", peer->name);
}

static int model_step(int id) {
    int dispatcher = airport->plane_count + airport->runway_count;
    if (id == dispatcher) {
        dispatcher_step(runway_ready);
    } else if (id >= airport->plane_count || plane_requested[id]) {
        actor_step(id);
    }
    return 0;
}

static const char *serve(int startup_ms) {
    int64_t deadline = now_ms() + startup_ms;
    int next_tick = 0, throttled = 0;
    while (!interrupted) {
        int64_t wait = deadline - now_ms();
        /* Верхний предел также закрывает гонку между проверкой сигнала и poll. */
        int timeout = throttled ? 20
            : wait <= 0 || (!running && start_requested) ? 0
            : wait > 100 ? 100 : (int)wait;
        if (transport_cycle(timeout)) return "NETWORK_FAILURE";
        if (interrupted) break;
        if (now_ms() < deadline && (running || !start_requested)) continue;
        throttled = !transport_tick_ready();
        if (throttled) continue;

        if (!running) {
            running = 1;
            event("SHIFT", "simulation started; seed=%u", airport->seed_value);
        }
        airport->current_tick = next_tick++;
        run_tick(model_step);
        if (check_invariants()) return "INVARIANT_FAILURE";
        if (io_failed()) return "IO_FAILURE";
        if (all_finished()) return "ALL_REQUESTS_COMPLETED";
        if (airport->max_ticks && airport->current_tick >= airport->max_ticks) return "SHIFT_ENDED";
        if (airport->current_tick >= 2000000000) return "TIME_LIMIT";
        deadline = now_ms() + airport->delay_ms;
    }
    return "USER_INTERRUPT";
}

static int valid_config_names(void) {
    for (int i = 0; i < airport->plane_count; ++i)
        if (!valid_token(airport->planes[i].number, NAME_LEN - 1)) return 0;
    for (int i = 0; i < airport->runway_count; ++i)
        if (!valid_token(airport->runways[i].name, NAME_LEN - 1)) return 0;
    for (int i = 0; i < airport->type_count; ++i)
        if (!valid_token(airport->types[i].name, NAME_LEN - 1)) return 0;
    return 1;
}

static void usage(const char *program) {
    printf("Usage: %s --bind IP --port PORT [-c FILE] [--startup-ms N]\n"
           "       [--delay-ms N] [--max-ticks N] [--seed N] [--log FILE|--no-log] [--quiet]\n"
           "Port 0 selects a free port. Set AIRPORT_CONTROL_TOKEN for administration over the network.\n",
           program);
}

int main(int argc, char **argv) {
    const char *host = NULL, *config = "configs/default.conf", *log_file = transport_log;
    int port = -1, startup_ms = 3000, seed = -1, delay = -1, max_ticks = -1;
    for (int i = 1; i < argc; ++i) {
        const char *key = argv[i];
        if (!strcmp(key, "--help") || !strcmp(key, "-h")) {
            usage(argv[0]);
            return 0;
        }
        if (!strcmp(key, "--quiet")) {
            quiet = 1;
            continue;
        }
        if (!strcmp(key, "--no-log")) {
            log_file = NULL;
            continue;
        }
        if (++i == argc) {
            usage(argv[0]);
            return 2;
        }
        const char *value = argv[i];
        if (!strcmp(key, "--bind")) host = value;
        else if (!strcmp(key, "--port") && !parse_number(value, 65535, &port)) {}
        else if (!strcmp(key, "--startup-ms") && !parse_number(value, 1000000, &startup_ms)) {}
        else if (!strcmp(key, "--seed") && !parse_number(value, 1000000, &seed)) {}
        else if (!strcmp(key, "--delay-ms") && !parse_number(value, 1000000, &delay)) {}
        else if (!strcmp(key, "--max-ticks") && !parse_number(value, 1000000, &max_ticks)) {}
        else if (!strcmp(key, "--config") || !strcmp(key, "-c")) config = value;
        else if (!strcmp(key, "--log")) log_file = value;
        else {
            fprintf(stderr, "Unknown or invalid option: %s\n", key);
            return 2;
        }
    }

    control_token = getenv("AIRPORT_CONTROL_TOKEN");
    if (!host || port < 0 || (control_token && !valid_token(control_token, NET_TOKEN_LIMIT))) {
        usage(argv[0]);
        return 2;
    }
    init_airport();
    if (load_config(config)) return 2;
    if (seed >= 0) airport->seed_value = (unsigned)seed;
    if (delay >= 0) airport->delay_ms = delay;
    if (max_ticks >= 0) airport->max_ticks = max_ticks;
    srand(airport->seed_value);
    if (generate_flows()) return 2;
    if (!valid_config_names()) {
        fprintf(stderr, "An aircraft, runway or type name contains an invalid protocol character.\n");
        return 2;
    }
    if (setup_signals()) {
        perror("signals");
        return 3;
    }

    int listener = transport_open(host, port, &port);
    if (listener < 0) {
        perror("server socket");
        return 3;
    }
    if (log_file && open_log_file(log_file)) {
        close(listener);
        return 2;
    }
    set_quiet_mode(1);
    set_output_listener(publish);
    dprintf(STDOUT_FILENO, "READY bind=%s port=%d aircraft=%d runways=%d startup_ms=%d\n",
            host, port, airport->plane_count, airport->runway_count, startup_ms);
    print_line("=== AIRPORT %s SIMULATION / VARIANT 31 ===", transport_name);
    print_line("seed=%u max_ticks=%d delay_ms=%d", airport->seed_value, airport->max_ticks, airport->delay_ms);
    const char *reason = serve(startup_ms);
    print_termination_event(reason);
    print_summary(reason);
    transport_shutdown(reason);
    close_log_file();
    dprintf(STDOUT_FILENO, "SERVER_END reason=%s tick=%d\n", reason, airport->current_tick);

    if (io_failed()) return 4;
    if (!strcmp(reason, "USER_INTERRUPT")) return 130;
    return !strcmp(reason, "ALL_REQUESTS_COMPLETED") || !strcmp(reason, "SHIFT_ENDED") ? 0 : 3;
}
