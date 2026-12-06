/* Windows side of the WSL gamepad pipe. See pad_win_line() in client/pad.c. */
#include <windows.h>
#include <xinput.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>

static volatile LONG last_ping;

static DWORD WINAPI listen_for_game(void *unused)
{
    (void)unused;
    HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
    char buf[32];
    DWORD n;
    while (ReadFile(input, buf, sizeof buf, &n, NULL) && n)
        InterlockedExchange(&last_ping, (LONG)GetTickCount());
    ExitProcess(0);
}

static bool changed(const XINPUT_GAMEPAD *a, const XINPUT_GAMEPAD *b)
{
    return a->wButtons != b->wButtons ||
           abs(a->bLeftTrigger - b->bLeftTrigger) >= 8 || abs(a->bRightTrigger - b->bRightTrigger) >= 8 ||
           abs(a->sThumbLX - b->sThumbLX) >= 256 || abs(a->sThumbLY - b->sThumbLY) >= 256 ||
           abs(a->sThumbRX - b->sThumbRX) >= 256 || abs(a->sThumbRY - b->sThumbRY) >= 256;
}

/* Keep the selected controller until it disconnects. Report that disconnect
 * before selecting another controller, so the game releases held inputs. */
static DWORD read_pad(DWORD slot, XINPUT_STATE *state)
{
    if (slot < XUSER_MAX_COUNT)
        return XInputGetState(slot, state) == ERROR_SUCCESS ? slot : XUSER_MAX_COUNT;
    for (DWORD i = 0; i < XUSER_MAX_COUNT; i++) {
        if (XInputGetState(i, state) == ERROR_SUCCESS)
            return i;
    }
    return XUSER_MAX_COUNT;
}

int main(void)
{
    InterlockedExchange(&last_ping, (LONG)GetTickCount());
    HANDLE listener = CreateThread(NULL, 0, listen_for_game, NULL, 0, NULL);
    if (!listener)
        return 1;
    CloseHandle(listener);

    DWORD previous_slot = XUSER_MAX_COUNT;
    bool first = true;
    XINPUT_GAMEPAD sent = {0};
    for (;;) {
        DWORD heard = (DWORD)InterlockedCompareExchange(&last_ping, 0, 0);
        if (GetTickCount() - heard >= 5000)
            return 0;

        XINPUT_STATE state;
        DWORD slot = read_pad(previous_slot, &state);
        bool new_slot = first || slot != previous_slot;
        previous_slot = slot;
        first = false;
        if (slot == XUSER_MAX_COUNT) {
            if (new_slot && (puts("N") < 0 || fflush(stdout) != 0))
                return 1;
            Sleep(500);
            continue;
        }
        const XINPUT_GAMEPAD *p = &state.Gamepad;
        if (new_slot || changed(p, &sent)) {
            if (printf("P %u %u %u %d %d %d %d\n", (unsigned)p->wButtons, (unsigned)p->bLeftTrigger,
                       (unsigned)p->bRightTrigger, p->sThumbLX, p->sThumbLY, p->sThumbRX, p->sThumbRY) < 0 ||
                fflush(stdout) != 0)
                return 1;
            sent = *p;
        }
        Sleep(4);
    }
}
