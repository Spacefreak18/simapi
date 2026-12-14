#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <poll.h>
#include <termios.h>
#include <signal.h>
#include <uv.h>
#include <yder.h>
#include <sys/types.h>
#include <pwd.h>
#include <libconfig.h>

#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>

#include <simapi.h>
#include <simdata.h>
#include <simmapper.h>
#include <simapi_mqtt.h>
#include "../simapi/simmap.h"
#include "../simapi/test.h"
#include "../simmap/basicmap.h"


#include "loopdata.h"
#include "parameters.h"
#include "dirhelper.h"
#include "confighelper.h"
#include "poke.h"

#define PID_FILE "/tmp/simd.pid"

bool compatmemmap;

Parameters* p;
LoopData* baton;
SimData* simdata;
SimMap* simmap;
SimCompatMap* compatmap;
GameCompatInfo* game_compat_info;
SimdSettings simds;

struct termios canonicalmode;
int stdin_is_tty = 0;

uv_poll_t pollt;
uv_timer_t gamefindtimer;
uv_timer_t datachecktimer;
uv_timer_t datamaptimer;
uv_timer_t mqtttimer;
uv_timer_t bridgeclosetimer;
uv_udp_t recv_socket;
bool recv_socket_initialized = false;
bool recv_socket_bound = false;

int appstate = 0;
int compat_info_size = 0;
int gamepid = 0;

void shmdatamapcallback(uv_timer_t* handle);
void mqttcallback(uv_timer_t* handle);
void datacheckcallback(uv_timer_t* handle);
void gamefindcallback(uv_timer_t* handle);
void bridgeclosecallback(uv_timer_t* handle);

void simapilib_loginfo(char* format, ...)
{
    y_log_message(Y_LOG_LEVEL_INFO, format);
}

void simapilib_logdebug(char* format, ...)
{
    y_log_message(Y_LOG_LEVEL_DEBUG, format);
}

void simapilib_logtrace(char* format, ...)
{
    y_log_message(Y_LOG_LEVEL_DEBUG, format);
}

int set_settings(Parameters* p, SimdSettings* simds)
{
    simds->force_udp = false;
    if(p->udp_count > 0)
    {
        simds->force_udp = p->udp;
    }

    simds->daemon = true;
    if(p->daemon_count > 0)
    {
        simds->daemon = p->daemon;
    }

    simds->auto_memmap = true;
    if(p->memmap_count > 0)
    {
        simds->auto_memmap = p->memmap;
    }

    simds->notify = true;
    if(p->notify_count > 0)
    {
        simds->notify = p->notify;
    }

    simds->mqtt = p->mqtt;
    simds->auto_bridge = p->bridge;

    simds->poke = false;
    if(p->poke == true)
    {
        simds->pokesetting = strdup(p->pokesetting);
        simds->poke = true;
    }


    if(p->targetval == false)
    {
        simds->poke = false;
    }
    else
    {
        simds->targetvalue = strdup(p->targetvalue);
    }
    fprintf(stderr, "starting simd\n");
}

static void close_walk_cb(uv_handle_t* handle, void* arg)
{
    if (!uv_is_closing(handle))
    {
        uv_close(handle, NULL);
    }
}
#define ASSERT(expr) expr

static bool configured_game_running(GameCompatInfo* games, int numgames)
{
    // A launcher can exit while its game runs on, as AC's does.
    char* names[2 * numgames + 1];
    int n = 0;
    for (int i = 0; i < numgames; i++)
    {
        if (games[i].LaunchExe != NULL)
            names[n++] = games[i].LaunchExe;
        if (games[i].LiveExe != NULL)
            names[n++] = games[i].LiveExe;
    }
    names[n] = NULL;

    return n > 0 && get_process_match(names, n).pid > 0;
}

void release()
{
    y_log_message(Y_LOG_LEVEL_INFO, "calling release method");
    uv_timer_stop(&gamefindtimer);
    uv_timer_stop(&datamaptimer);
    uv_timer_stop(&datachecktimer);
    if (recv_socket_initialized)
    {
        uv_udp_recv_stop(&recv_socket);
    }
    uv_timer_stop(&bridgeclosetimer);
    uv_walk(uv_default_loop(), close_walk_cb, NULL);
    uv_run(uv_default_loop(), UV_RUN_DEFAULT);
    uv_loop_close(uv_default_loop());
    uv_library_shutdown();

    if(compatmemmap == true)
    {
        // Keep the files while a game or bridge still uses them, so a restarted
        // simd maps the same ones; otherwise nothing else would remove them.
        pid_t bridge = (baton != NULL) ? baton->bridge_pid : 0;
        if (configured_game_running(game_compat_info, compat_info_size) || is_pid_running(bridge))
        {
            y_log_message(Y_LOG_LEVEL_INFO, "A game or its bridge is still running, keeping its bridged memory");
            simapi_compatmap_close(compatmap);
        }
        else
        {
            simapi_compatmap_free(compatmap);
        }
        free(compatmap);
    }

    simapi_sim_clear(simdata, simmap, true);
    simapi_universalmap_free(simmap);
    free(simmap);

    free(baton);
    free(simdata);
    if(compat_info_size > 0)
    {
        for(int i = 0; i < compat_info_size; i++)
        {
            free(game_compat_info[i].Name);
            free(game_compat_info[i].LaunchExe);
            free(game_compat_info[i].LiveExe);
        }
        free(game_compat_info);
    }
    free(p);

    free(simds.home_dir);
    free(simds.configfile);

    unlink(PID_FILE);

    y_close_logs();
}

// Signal handler for SIGTERM and SIGINT
void handle_sigterm(int sig)
{
    const char* signame = (sig == SIGTERM) ? "SIGTERM" : "SIGINT";
    y_log_message(Y_LOG_LEVEL_DEBUG, "%s received. Exiting gracefully...", signame);

    // Restore terminal settings if we modified them
    if (stdin_is_tty)
    {
        tcsetattr(0, TCSANOW, &canonicalmode);
    }

    release();
    exit(0);
}

void releaseloop(LoopData* f, SimData* simdata, SimMap* simmap)
{
    SimdSettings simds = f->simds;

    if(f->releasing == false)
    {

        f->releasing = true;
        appstate = 1;
        uv_timer_stop(&datamaptimer);
        uv_timer_stop(&mqtttimer);
        y_log_message(Y_LOG_LEVEL_INFO, "Stopped data mapping, please wait");
        f->uion = false;

        if(simds.mqtt == true)
        {
            if(f->mqtt_ctx != NULL)
            {
                if(mqtt_is_connected(f->mqtt_ctx) == true)
                {

                    mqtt_close(f->mqtt_ctx);
                }
            }
        }

        // help things spin down
        simdata->simstatus = 0;
        simdata->rpms = 0;
        simdata->velocity = 0;
        // Properly close the UDP socket if it's open
        if (recv_socket_initialized)
        {
            if (uv_is_active((uv_handle_t*)&recv_socket))
            {
                uv_udp_recv_stop(&recv_socket);
            }
            // Close the socket handle so it can be reinitialized with a different port
            if (!uv_is_closing((uv_handle_t*)&recv_socket))
            {
                uv_close((uv_handle_t*)&recv_socket, NULL);
            }
            recv_socket_initialized = false;
            recv_socket_bound = false;
        }

        int r = simapi_sim_clear(simdata, simmap, true);
        y_log_message(Y_LOG_LEVEL_DEBUG, "simfree returned %i", r);
        if(simds.auto_memmap == true)
        {
            simapi_compatmap_clear(compatmap);
            y_log_message(Y_LOG_LEVEL_DEBUG, "cleared memory mapped files");
        }
        //y_log_message(Y_LOG_LEVEL_INFO, "stopped mapping data, press q again to quit");

        f->releasing = false;
        if(appstate > 1)
        {
            appstate = 1;
        }
    }

}

void mqttcallback(uv_timer_t* handle)
{
    void* b = uv_handle_get_data((uv_handle_t*) handle);
    LoopData* f = (LoopData*) b;
    SimData* simdata = f->simdata;
    SimdSettings simds = f->simds;
    if (appstate == 2)
    {
        mqtt_poll(f->mqtt_ctx);
        
        if (mqtt_is_connected(f->mqtt_ctx))
        {
            mqtt_publish_packet(f->mqtt_ctx, simdata);
        }
        
        mqtt_poll(f->mqtt_ctx);
    }
}

void shmdatamapcallback(uv_timer_t* handle)
{
    void* b = uv_handle_get_data((uv_handle_t*) handle);
    LoopData* f = (LoopData*) b;
    SimData* simdata = f->simdata;
    SimdSettings simds = f->simds;
    //appstate = 2;
    if (appstate == 2)
    {
        simapi_datamap(simdata, simmap, f->sim, false, NULL);
    }

    if (f->simstate == false || simdata->simstatus <= 1 || appstate <= 1)
    {
        releaseloop(f, simdata, simmap);
        y_log_message(Y_LOG_LEVEL_INFO, "Restarting Data Check Thread.");
        uv_timer_start(&datachecktimer, datacheckcallback, 1000, 1000);
    }
}

void on_alloc(uv_handle_t* client, size_t suggested_size, uv_buf_t* buf)
{
    buf->base = malloc(suggested_size);
    buf->len = suggested_size;
    bzero(buf->base, suggested_size);
}

static void on_udp_recv(uv_udp_t* handle, ssize_t nread, const uv_buf_t* rcvbuf, const struct sockaddr* addr, unsigned flags)
{
    if (nread <= 0)
    {
        free(rcvbuf->base);
        return;
    }

    if (nread > 0)
    {
        y_log_message(Y_LOG_LEVEL_DEBUG, "UDP packet received: %zd bytes", nread);
    }

    char* a;
    a = rcvbuf->base;

    void* b = uv_handle_get_data((uv_handle_t*) handle);
    LoopData* f = (LoopData*) b;
    SimData* simdata = f->simdata;

    if (appstate == 2)
    {
        simapi_datamap(simdata, simmap, f->sim, true, a);
    }
    else
    {
        y_log_message(Y_LOG_LEVEL_DEBUG, "UDP packet received but appstate is %d (expected 2)", appstate);
    }

    /*
     * Relaxed shutdown condition: only stop mapping if explicitly requested
     * (appstate <= 1) or if the simulation state is definitively off. We no
     * longer shut down based on simstatus <= 1 from a single packet, as DR2 can
     * report MENU status (runTime = 0) during countdowns in Rally Cross.
     */
    if (f->simstate == false || appstate <= 1)
    {
        releaseloop(f, simdata, simmap);
    }

    free(rcvbuf->base);
}

int startudp(int port)
{
    // Already bound successfully - nothing to do
    if (recv_socket_bound)
    {
        return 0;
    }
    // Socket active or closing - wait for it to settle
    if (recv_socket_initialized && (uv_is_active((uv_handle_t*)&recv_socket) || uv_is_closing((uv_handle_t*)&recv_socket)))
    {
        return 0;
    }
    if (!recv_socket_initialized)
    {
        uv_udp_init(uv_default_loop(), &recv_socket);
        uv_handle_set_data((uv_handle_t*) &recv_socket, (void*) baton);
        recv_socket_initialized = true;
    }
    struct sockaddr_in recv_addr;
    uv_ip4_addr("0.0.0.0", port, &recv_addr);
    int err = uv_udp_bind(&recv_socket, (const struct sockaddr *) &recv_addr, UV_UDP_REUSEADDR);
    y_log_message(Y_LOG_LEVEL_DEBUG, "udp bind result is %i for port %i", err, port);

    if (err == 0)
    {
        recv_socket_bound = true;
    }

    return err;
}

/* Paths handed to the bridge launch are the host's whenever this is a Flatpak
 * build; everywhere else this is the ordinary local check. */
static bool bridge_file_exists(const char* path)
{
    if (path == NULL)
    {
        return false;
    }
    if (simapi_in_flatpak())
    {
        return simapi_host_file_exists(path) ? true : false;
    }
    return does_file_exist(path);
}

void bridgeclosecallback(uv_timer_t* handle)
{
    void* b = uv_handle_get_data((uv_handle_t*) handle);
    LoopData* f = (LoopData*) b;
    SimData* simdata = f->simdata;

    if(is_pid_running(f->game_pid) == 0)
    {

        y_log_message(Y_LOG_LEVEL_INFO, "No longer detected game pid %i, so closing bridge pid %i", f->game_pid, f->bridge_pid);;

        if(simds.notify == true)
        {
            char cmd[512];
            snprintf(cmd, sizeof(cmd), "%snotify-send -t 3000 \"%s\" \"game stopped\"",
                     simapi_in_flatpak() ? "flatpak-spawn --host " : "", "simd");
            system(cmd);
        }

        if(f->bridge_pid > 0)
        {
            kill(f->bridge_pid, SIGTERM);
            y_log_message(Y_LOG_LEVEL_INFO, "Sent SIGTERM to bridge pid");
        }
        f->bridge_pid = 0;
        f->game_pid = 0;

        appstate = 1;
        releaseloop(f, simdata, simmap);

        uv_timer_stop(handle);
        uv_timer_stop(&datachecktimer);

        //simfree is called by releaseloop
        //int r = simfree(simdata, simmap, f->sim);
        //y_log_message(Y_LOG_LEVEL_DEBUG, "simfree returned %i.", r);


        if(simds.auto_bridge == true)
        {
            y_log_message(Y_LOG_LEVEL_INFO, "Starting Bridge Polling Thread.");
            uv_timer_start(&gamefindtimer, gamefindcallback, 1000, 1000);
        }
        else
        {
            y_log_message(Y_LOG_LEVEL_INFO, "Starting Data Check Thread.");
            uv_timer_start(&datachecktimer, datacheckcallback, 1000, 1000);
        }
    }
}

static bool same_dir(const char* a, const char* b)
{
    size_t la = strlen(a);
    size_t lb = strlen(b);
    while (la > 1 && a[la - 1] == '/')
        la--;
    while (lb > 1 && b[lb - 1] == '/')
        lb--;
    return la == lb && strncmp(a, b, la) == 0;
}

// A bridge left running by an earlier simd still serves the game; starting
// another would leave one of them orphaned in the prefix when the game exits.
static pid_t running_bridge(const char* bridge_exe, const char* wineprefix)
{
    const char* name = strrchr(bridge_exe, '/');
    name = (name != NULL) ? name + 1 : bridge_exe;
    char* names[] = { (char*) name, NULL };
    struct SimProcessInfo p = get_process_match(names, 1);
    if (p.pid <= 0)
    {
        return 0;
    }

    char* prefix = getEnvValueForPid(p.pid, "WINEPREFIX");
    bool same = prefix != NULL && same_dir(prefix, wineprefix);
    free(prefix);
    return same ? p.pid : 0;
}

// Files kept from an earlier run are stale unless a game is still writing
// them, and some, such as AC's static data, are written only once.
static void clear_if_no_game(SimCompatMap* compatmap, GameCompatInfo* games, int numgames)
{
    if (configured_game_running(games, numgames))
    {
        y_log_message(Y_LOG_LEVEL_INFO, "A configured game is running, keeping its bridged memory");
        return;
    }
    simapi_compatmap_clear(compatmap);
}

void gamefindcallback(uv_timer_t* handle)
{
    void* b = uv_handle_get_data((uv_handle_t*) handle);
    LoopData* f = (LoopData*) b;
    SimdSettings simds = f->simds;
    GameCompatInfo* game_compat_info = f->game_compat_info;


    int i = 0;
    int gamepid = -1;
    int sim = 0;
    char* pidstrings[f->compat_info_size];

    for(int i = 0; i < f->compat_info_size; i++)
    {
        pidstrings[i] = game_compat_info[i].LaunchExe;
    }
    
    char* tmp_launch_exe = game_compat_info[i].LaunchExe;
    struct SimProcessInfo pidinfo = get_process_match(pidstrings, f->compat_info_size);
    gamepid = pidinfo.pid;
    if(pidinfo.pid > 0)
    {
        sim = game_compat_info[pidinfo.pos].GameId;
        y_log_message(Y_LOG_LEVEL_INFO, "found a specified launch process for gameid %i running at pid %i.", sim, gamepid);
    }
   
    // try to find a sim if the game is not configured to have a bridge in the config file
    if(gamepid <= 0 && sim <= 0)
    {
        i = -1;
        SimInfo si;
        sim = simapi_get_sim_exe(&si);
        gamepid = si.pid;
    }

    int err = 0;
    if(sim > 0)
    {
        y_log_message(Y_LOG_LEVEL_INFO, "Detected simulator id %i, starting appropriate bridge if necessary.", sim);


        f->game_pid = gamepid;
        if(simapi_does_sim_need_bridge(sim) == true && err == 0 && i > -1)
        {

            pid_t pid = gamepid;
            const char* env_var1 = "STEAM_COMPAT_TOOL_PATHS"; // this will need to be interpreted
            const char* env_var2 = "STEAM_COMPAT_DATA_PATH"; // this will be exactly what we need except append /pfx
            const char* env_var3 = "SIMD_BRIDGE_EXE"; // this will be exactly what we need
            const char* env_var4 = "SIMD_WRAP_EXE"; // this will be exactly what we need
            char* env_steam_compat_tool = getEnvValueForPid(pid, env_var1);
            char* env_steam_compat_data = getEnvValueForPid(pid, env_var2);
            char* env_simd_bridge_exe = getEnvValueForPid(pid, env_var3);
            char* env_simd_wrap_exe = getEnvValueForPid(pid, env_var4);

            if(env_steam_compat_tool == NULL || env_steam_compat_data == NULL || env_simd_bridge_exe == NULL)
            {
                err = -1;
                y_log_message(Y_LOG_LEVEL_WARNING, "Could not find one or all of the necessary environment variables. Found %s %s %s", env_steam_compat_tool, env_steam_compat_data, env_simd_bridge_exe);
                free(env_steam_compat_tool);
                free(env_steam_compat_data);
                free(env_simd_bridge_exe);
                free(env_simd_wrap_exe);
            }
            else
            {
                y_log_message(Y_LOG_LEVEL_DEBUG, "Retrieved env vars %s and %s and %s", env_steam_compat_tool, env_steam_compat_data, env_simd_bridge_exe);
            }

            char* wineprefix = NULL;
            if(err == 0)
            {
                if(env_steam_compat_data != NULL)
                {
                    asprintf(&wineprefix, "WINEPREFIX=%s/pfx", env_steam_compat_data);
                    free(env_steam_compat_data);
                }
            }

            char* wineexe = NULL;
            if(err == 0)
            {
                char* token = strtok(env_steam_compat_tool, ":");
                if(token != NULL)
                {
                    char* pathcheck1 = NULL;
                    asprintf(&pathcheck1, "%s/dist/bin/wine", token);
                    /* Proton lives on the host, so ask the host. Locally this
                     * always answered false under Flatpak and the bridge was
                     * never launched. */
                    if(bridge_file_exists(pathcheck1) == true)
                    {
                        wineexe = strdup(pathcheck1);
                    }
                    if(pathcheck1 != NULL)
                    {
                        free(pathcheck1);
                    }
                    pathcheck1 = NULL;
                    if(wineexe == NULL)
                    {
                        asprintf(&pathcheck1, "%s/files/bin/wine", token);
                        if(bridge_file_exists(pathcheck1) == true)
                        {
                            wineexe = strdup(pathcheck1);
                        }
                    }
                    if(pathcheck1 != NULL)
                    {
                        free(pathcheck1);
                    }
                    pathcheck1 = NULL;
                }
                free(env_steam_compat_tool);

                if(wineexe != NULL)
                {
                    y_log_message(Y_LOG_LEVEL_DEBUG, "Determined wine executable path %s", wineexe);
                }
            }


            pid_t bridge = 0;
            if(err == 0)
            {
                bridge = running_bridge(env_simd_bridge_exe, wineprefix + strlen("WINEPREFIX="));
            }
            if(bridge > 0)
            {
                y_log_message(Y_LOG_LEVEL_INFO, "Reusing bridge pid %i already running in the game's prefix", bridge);
                f->bridge_pid = bridge;
                free(wineexe);
                free(wineprefix);
                free(env_simd_bridge_exe);
                free(env_simd_wrap_exe);
                uv_timer_start(&datachecktimer, datacheckcallback, 5, 1000);
                uv_timer_stop(handle);
            }
            else if(err == 0)
            {
                y_log_message(Y_LOG_LEVEL_DEBUG, "No errors found, will attempt to fork a process like this WINEFSYNC=1 %s %s %s", wineprefix, wineexe, env_simd_bridge_exe);

                static char* newargv[]= {"/usr/bin/steam-run", "/usr/bin/wine", "/home/user/git/simshmbridge/assets/acbridge.exe", NULL};
                static char* newenviron[]= {"WINEPREFIX=/home/user/.local/share/Steam/steamapps/compatdata/244210", "WINEFSYNC=1", NULL};

                if(env_simd_wrap_exe == NULL)
                {
                    newargv[0] = wineexe;
                    newargv[1] = env_simd_bridge_exe;
                    newargv[2] = NULL;
                }
                else
                {
                    y_log_message(Y_LOG_LEVEL_DEBUG, "Using wrap exe path %s", env_simd_wrap_exe);
                    newargv[0] = env_simd_wrap_exe;
                    newargv[1] = wineexe;
                    newargv[2] = env_simd_bridge_exe;
                }
                newenviron[0] = wineprefix;

                //newenviron[2] = winebin;

                uint8_t ret = 0;
                pid_t process;
                process = fork();
                f->bridge_pid = process;
                if (process == 0)
                {
                    if (setsid() == -1)
                    {
                    }

                    int devnull = open("/dev/null", O_RDONLY);
                    if (devnull == -1)
                    {
                    }

                    dup2(devnull, STDIN_FILENO);
                    dup2(devnull, STDOUT_FILENO);
                    dup2(devnull, STDERR_FILENO);
                    if (devnull > 2)
                    {
                        close(devnull);
                    }

                    char* target = (env_simd_wrap_exe == NULL) ? wineexe : env_simd_wrap_exe;

                    if(simapi_in_flatpak())
                    {
                        /* Proton, its prefix and the bridge exe are all on the
                         * host; execve here would look for them inside the
                         * runtime. --env carries the environment across, since
                         * flatpak-spawn does not pass this one through, and
                         * --watch-bus ties the host process's lifetime to this
                         * one so the existing SIGTERM teardown still ends it. */
                        char* hostargv[16];
                        char envopts[4][512];
                        int n = 0;
                        int e = 0;

                        hostargv[n++] = "flatpak-spawn";
                        hostargv[n++] = "--host";
                        hostargv[n++] = "--watch-bus";
                        for(int i = 0; newenviron[i] != NULL && e < 4; i++)
                        {
                            snprintf(envopts[e], sizeof(envopts[e]), "--env=%s", newenviron[i]);
                            hostargv[n++] = envopts[e];
                            e++;
                        }
                        for(int i = 0; newargv[i] != NULL && n < 15; i++)
                        {
                            hostargv[n++] = newargv[i];
                        }
                        hostargv[n] = NULL;

                        ret = execvp("flatpak-spawn", hostargv);
                    }
                    else
                    {
                        ret = execve(target, newargv, newenviron);
                    }
                    _exit(127);
                }
                free(wineexe);
                free(wineprefix);
                free(env_simd_bridge_exe);
                free(env_simd_wrap_exe);

                if(process > 0)
                {
                    y_log_message(Y_LOG_LEVEL_DEBUG, "Fork was successful looking for data next");
                    //double check that process is running
                    uv_timer_start(&datachecktimer, datacheckcallback, 5, 1000);
                    uv_timer_stop(handle);
                }
                if(process == -1)
                {
                    y_log_message(Y_LOG_LEVEL_DEBUG, "Could not fork a bridge process");
                }
            }
        }
        else
        {
            y_log_message(Y_LOG_LEVEL_DEBUG, "sim %i does not require a compatibility exe, will continue to mapping data", sim);
            uv_timer_start(&datachecktimer, datacheckcallback, 0, 1000);
            uv_timer_stop(handle);
        }

        // start a timer to check if this game stops so we can start looking for a running game again if it does
        uv_timer_start(&bridgeclosetimer, bridgeclosecallback, 5, 1000);

        if(err == 0)
        {
            if(simds.notify == true)
            {
                char cmd[512];
                const char* gamename = simapi_gametofullstr(sim);
                snprintf(cmd, sizeof(cmd), "%snotify-send -t 3000 \"%s\" \"Detected %s (%i)\"",
                        simapi_in_flatpak() ? "flatpak-spawn --host " : "", "simd", gamename, sim);
                system(cmd);
            }
        }
    }
    if (appstate == 0)
    {
        y_log_message(Y_LOG_LEVEL_INFO, "stopping checking for exe");
        uv_timer_stop(handle);
    }
}


void udpstart(LoopData* f, SimData* simdata, SimMap* simmap)
{
    if (appstate == 2)
    {
        simapi_datamap(simdata, simmap, f->sim, true, NULL);
    }
}

void datacheckcallback(uv_timer_t* handle)
{
    y_log_message(Y_LOG_LEVEL_DEBUG, "datacheckcallback triggered");
    void* b = uv_handle_get_data((uv_handle_t*) handle);
    LoopData* f = (LoopData*) b;
    SimData* simdata = f->simdata;
    SimdSettings simds = f->simds;

    if ( appstate == 1 )
    {
        SimInfo si = simapi_get_sim(simdata, simmap, false, startudp, true);
        //TODO: move all this to a siminfo struct in loop_data
        f->simstate = si.isSimOn;
        f->sim = si.simulatorapi;
        f->use_udp = si.SimUsesUDP;
    }
    if (f->simstate == true && simdata->simstatus >= 2)
    {
        if ( appstate == 1 )
        {
            appstate++;

            if(f->use_udp == true)
            {
                y_log_message(Y_LOG_LEVEL_INFO, "udp detected for this sim title");
                udpstart(f, simdata, simmap);
                uv_udp_recv_start(&recv_socket, on_alloc, on_udp_recv);
            }
            else
            {
                uv_timer_start(&datamaptimer, shmdatamapcallback, 2000, 16);
            }
            if(simds.mqtt == true)
            {
                y_log_message(Y_LOG_LEVEL_INFO, "starting mqtt thread");
                const char *home = getenv("HOME");
                if (home)
                {
                    char path[512];
                    snprintf(path, sizeof(path), "%s/.config/simd/mqtt.config", home);
                    
                    config_t cfg;
                    config_init(&cfg);
                    
                    bool config_valid = true;
                    if (!config_read_file(&cfg, path))
                    {
                        y_log_message(Y_LOG_LEVEL_ERROR, "MQTT config error: %s:%d - %s", config_error_file(&cfg), config_error_line(&cfg),
                            config_error_text(&cfg));
                        config_destroy(&cfg);
                        config_valid = false;
                    }
               
                    if(config_valid == true)
                    {
                        f->mqtt_ctx = mqtt_open(&cfg, "simd-client");
                        
                        config_destroy(&cfg);

                        if (!f->mqtt_ctx)
                        {
                            y_log_message(Y_LOG_LEVEL_WARNING, "Failed to initialize MQTT");
                        }
                        else
                        {
                            uv_timer_start(&mqtttimer, mqttcallback, 2000, 16); 
                        }
                    }
                }
            }
            uv_timer_stop(handle);
        }
    }

    if (appstate == 0)
    {
        y_log_message(Y_LOG_LEVEL_INFO, "stopped checking for data");
        uv_timer_stop(handle);
    }
}

void cb(uv_poll_t* handle, int status, int events)
{
    void* b = uv_handle_get_data((uv_handle_t*) handle);
    LoopData* f = (LoopData*) b;
    char ch;
    scanf("%c", &ch);
    if (ch == 'q')
    {
        if(f->releasing == false)
        {
            appstate--;
            y_log_message(Y_LOG_LEVEL_INFO, "User requested stop appstate is now %i", appstate);
            fflush(stdout);
        }
    }

    if (appstate == 0)
    {
        y_log_message(Y_LOG_LEVEL_INFO, "simd is exiting...");
        uv_timer_stop(&datachecktimer);
        uv_timer_stop(&mqtttimer);
        if (recv_socket_initialized)
        {
            uv_udp_recv_stop(&recv_socket);
        }
        uv_timer_stop(&bridgeclosetimer);
        uv_timer_stop(&gamefindtimer);
        uv_poll_stop(handle);
    }
}

/**
 * @brief Main entry point of the program.
 *
 * This function initializes the application and starts the main loop.
 *
 * @return Exit status of the program.
 */
int main(int argc, char** argv)
{
    char* home_dir_str = getpwuid(getuid())->pw_dir;
    if(home_dir_str == NULL)
    {
        fprintf(stderr, "You need a home directory");
        return 0;
    }
    simds.home_dir = strdup(home_dir_str);


    // cli parameters
    p = malloc(sizeof(Parameters));
    ConfigError ppe = getParameters(argc, argv, p);
    set_settings(p, &simds);
    if (ppe == E_SUCCESS_AND_EXIT)
    {
        goto cleanup_final;
    }
    int ylog_mode = Y_LOG_MODE_FILE;
    if(simds.daemon == false)
    {
        ylog_mode = Y_LOG_MODE_CONSOLE;
    }

    int ylog_level = Y_LOG_LEVEL_INFO;
    if(p->verbosity_count > 0)
    {
        ylog_level = Y_LOG_LEVEL_DEBUG;
    }


    int pid_file_fd = open(PID_FILE, O_WRONLY | O_CREAT | O_EXCL, 0666);
    if(pid_file_fd == -1)
    {
        if( simds.poke == true )
        {
            fprintf(stderr, "poke enabled and attempting poke.\n");
            poke(simds);
        }
        fprintf(stderr, "simd daemon already running, please remove /tmp/simd.pid if this is not the case.\n");

        goto cleanup_final;
    }


    y_init_logs("simd", ylog_mode, ylog_level, "/tmp/simd.log", "Initializing logs");
    y_log_message(Y_LOG_LEVEL_INFO, "Started. Found home directory and interpreted parameters.\n");

    // config file
    bool good_config = false;
    char* configfile;
    asprintf(&simds.configfile, "%s%s", simds.home_dir, "/.config/simd/simd.config");
    config_t cfg;
    config_init(&cfg);
    if (!config_read_file(&cfg, simds.configfile))
    {
        char* configerror;
        asprintf(&configerror, "%s:%d - %s\n", config_error_file(&cfg), config_error_line(&cfg), config_error_text(&cfg));
        config_destroy(&cfg);
        y_log_message(Y_LOG_LEVEL_WARNING, "Error with config file: %s", configerror);
        y_log_message(Y_LOG_LEVEL_WARNING, "Disabling Automatic Bridge Mode");
        free(configerror);
    }
    else
    {
        y_log_message(Y_LOG_LEVEL_INFO, "Opened and validated simd configuration file");
        good_config = true;
    }
    config_destroy(&cfg);


    if(good_config == true)
    {
        compat_info_size = getNumberOfConfigs(simds.configfile);
        game_compat_info = malloc(compat_info_size * sizeof(GameCompatInfo));

        loadconfig(simds, compat_info_size, game_compat_info);

        y_log_message(Y_LOG_LEVEL_INFO, "Successfully loaded simd configuration file");
    }

    struct termios newsettings;

    /* Register signal handlers for clean shutdown (both daemon and non-daemon modes) */
    signal(SIGTERM, handle_sigterm);
    signal(SIGINT, handle_sigterm);

    if(simds.daemon == true)
    {
        y_log_message(Y_LOG_LEVEL_DEBUG, "Forking daemon");
        pid_t pid;

        /* Fork off the parent process */
        pid = fork();

        /* An error occurred */
        if (pid < 0)
        {
            exit(EXIT_FAILURE);
        }

        /* Success: Let the parent terminate */
        if (pid > 0)
        {
            exit(EXIT_SUCCESS);
        }

        /* On success: The child process becomes session leader */
        if (setsid() < 0)
        {
            exit(EXIT_FAILURE);
        }

        /* Catch, ignore and handle signals */
        //TODO: Implement a working signal handler */
        signal(SIGCHLD, SIG_IGN);
        signal(SIGHUP, SIG_IGN);
        /* Fork off for the second time*/
        pid = fork();

        /* An error occurred */
        if (pid < 0)
        {
            exit(EXIT_FAILURE);
        }

        /* Success: Let the parent terminate */
        if (pid > 0)
        {
            char pidbuf[32];
            int len = snprintf(pidbuf, sizeof(pidbuf), "%ld\n", (long)pid);
            ssize_t ret = write(pid_file_fd, pidbuf, len);
            close(pid_file_fd);
            exit(EXIT_SUCCESS);
        }

        /* Set new file permissions */
        umask(0);

        /* Change the working directory to the root directory */
        /* or another appropriated directory */
        chdir("/");

        /* Close all open file descriptors */
        int x;
        for (x = sysconf(_SC_OPEN_MAX); x>=0; x--)
        {
            close (x);
        }

        y_log_message(Y_LOG_LEVEL_DEBUG, "Started daemon mode");
    }
    else
    {
        stdin_is_tty = isatty(STDIN_FILENO);
        if(stdin_is_tty)
        {
            tcgetattr(0, &canonicalmode);
            newsettings = canonicalmode;
            newsettings.c_lflag &= (~ICANON & ~ECHO);
            newsettings.c_cc[VMIN] = 1;
            newsettings.c_cc[VTIME] = 0;
            tcsetattr(0, TCSANOW, &newsettings);
            char ch;
            struct pollfd mypoll = { STDIN_FILENO, POLLIN|POLLPRI };
        }
        char pidbuf[32];
        int len = snprintf(pidbuf, sizeof(pidbuf), "%ld\n", (long)getpid());
        ssize_t ret = write(pid_file_fd, pidbuf, len);
        close(pid_file_fd);
    }

    simapi_set_log_info(simapilib_loginfo);
    if(p->verbosity_count>0)
    {
        simapi_set_log_debug(simapilib_logdebug);
        simapi_set_log_trace(simapilib_logtrace);
    }

    simdata = malloc(sizeof(SimData));
    bzero(simdata, sizeof(SimData));

    simmap = simapi_simmap_create();

    simapi_universalmap_open(simmap, simdata);
    if (simmap->fd != -1)
    {
        y_log_message(Y_LOG_LEVEL_INFO, "Successfully opened universal shared memory (fd: %d)", simmap->fd);
    }
    else
    {
        y_log_message(Y_LOG_LEVEL_ERROR, "Failed to open universal shared memory!");
    }
    y_log_message(Y_LOG_LEVEL_INFO, "SimApi Version: %i\n", simdata->simapiversion);

    compatmemmap = false;
    if(simds.auto_memmap == true)
    {
        compatmemmap = true;
        compatmap = malloc(sizeof(SimCompatMap));
        simapi_compatmap_open(compatmap);
        clear_if_no_game(compatmap, game_compat_info, compat_info_size);
    }

    baton = (LoopData*) malloc(sizeof(LoopData));
    baton->simdata = simdata;
    baton->simstate = false;
    baton->uion = false;
    baton->releasing = false;
    baton->sim = 0;
    baton->bridge_pid = 0;
    baton->game_pid = 0;
    baton->simds = simds;
    baton->mqtt_ctx = NULL;
    baton->compat_info_size = compat_info_size;
    baton->game_compat_info = game_compat_info;
    baton->req.data = (void*) baton;


    appstate = 1;
    y_log_message(Y_LOG_LEVEL_DEBUG, "setting initial app state");
    uv_timer_init(uv_default_loop(), &gamefindtimer);
    uv_timer_init(uv_default_loop(), &bridgeclosetimer);
    uv_timer_init(uv_default_loop(), &datachecktimer);
    uv_timer_init(uv_default_loop(), &datamaptimer);
    uv_timer_init(uv_default_loop(), &mqtttimer);

    uv_handle_set_data((uv_handle_t*) &gamefindtimer, (void*) baton);
    uv_handle_set_data((uv_handle_t*) &bridgeclosetimer, (void*) baton);
    uv_handle_set_data((uv_handle_t*) &datachecktimer, (void*) baton);
    uv_handle_set_data((uv_handle_t*) &datamaptimer, (void*) baton);
    uv_handle_set_data((uv_handle_t*) &mqtttimer, (void*) baton);

    y_log_message(Y_LOG_LEVEL_INFO, "Searching for sim data... Press q to quit...\n");
    if(simds.auto_bridge == true)
    {
        y_log_message(Y_LOG_LEVEL_INFO, "Starting Bridge Polling Thread.");
        uv_timer_start(&gamefindtimer, gamefindcallback, 1000, 1000);
    }
    else
    {
        y_log_message(Y_LOG_LEVEL_INFO, "Starting Data Mapping Thread.");
        uv_timer_start(&datachecktimer, datacheckcallback, 1000, 1000);
    }

    if(simds.daemon == false && stdin_is_tty)
    {
        uv_poll_init(uv_default_loop(), &pollt, 0);
        uv_handle_set_data((uv_handle_t*) &pollt, (void*) baton);
        uv_poll_start(&pollt, UV_READABLE, cb);
    }

    uv_run(uv_default_loop(), UV_RUN_DEFAULT);

    if(simds.daemon==false && stdin_is_tty)
    {
        fflush(stdout);
        tcsetattr(0, TCSANOW, &canonicalmode);
        uv_poll_stop(&pollt);
        release();
    }

cleanup_final:

    y_close_logs();
    return 0;
}
