"""Test admin script for the dedicated server. Runs under Python 2.3.4 too."""
import sys

import bf2
import host

playing = False
ticks = 0


def on_status(status):
    global playing
    playing = status == bf2.GameStatus.Playing


def init():
    host.registerGameStatusHandler(on_status)


def checkpoint(tick):
    from game.gamemodes import gpm_cq
    game = bf2.gameLogic
    version = sys.version.split()[0]
    state = 'playing %s %s points=%d tickets=%d,%d' % (
        game.getMapName().lower(), bf2.serverSettings.getGameMode().lower(),
        len(gpm_cq.g_controlPoints), game.getTickets(1), game.getTickets(2))
    log = open('checkpoints.txt', 'a')  # breakpoint
    log.write('%d %s %s\n' % (tick, version, state))
    log.close()


def update():
    global ticks
    if playing:
        ticks += 1
        if ticks in (5, 155):
            checkpoint(ticks)
        if ticks == 155:
            host.rcon_invoke('quit')


def shutdown():
    pass
