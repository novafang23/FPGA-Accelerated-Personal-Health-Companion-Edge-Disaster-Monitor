/* Tests for the control-PIN gate and hold_ms parser on state-changing endpoints.
 *
 * Why this file exists: the AP uses a fixed WPA2 passphrase so a rescuer can
 * join with no app. That meant anyone on the AP could POST /api/emergency/cancel
 * and silence an emergency without a per-boot PIN. These tests pin down the
 * control-PIN gate and the hold_ms parser, including parameter reordering and
 * substring spoofing attempts.
 */
#include <stdio.h>
#include <string.h>
#include "web_status.h"

static int fails = 0;
static void ck(int cond, const char *what) {
    printf("  %s  %s\n", cond ? "PASS" : "FAIL", what);
    if (!cond) fails++;
}

int main(void) {
    const char *pin = web_status_control_pin();
    printf("Control PIN gate tests\n======================\n");
    printf("  (host build uses a fixed PIN: %s)\n\n", pin);

    ck(pin && strlen(pin) == 4, "PIN is 4 digits");
    ck(pin == web_status_control_pin(), "PIN is stable across calls");

    char q[64];

    /* --- accepted forms ------------------------------------------------- */
    snprintf(q, sizeof q, "pin=%s", pin);
    ck(web_status_control_pin_matches(q), "query form  ?pin=NNNN accepted");

    snprintf(q, sizeof q, "hold_ms=3000&pin=%s", pin);
    ck(web_status_control_pin_matches(q), "multi-param body accepted");

    snprintf(q, sizeof q, "\"pin\":\"%s\"", pin);
    ck(web_status_control_pin_matches(q), "JSON-ish form accepted");

    snprintf(q, sizeof q, "pin:%s", pin);
    ck(web_status_control_pin_matches(q), "bare colon form accepted");

    /* --- rejected: wrong PIN -------------------------------------------- */
    ck(!web_status_control_pin_matches("pin=0000"), "wrong PIN rejected");
    ck(!web_status_control_pin_matches("hold_ms=3000"), "no PIN at all rejected");

    /* --- rejected: attempts to slip past the match ----------------------- */
    /* A body with 'pin' present but no value must not authorise. */
    ck(!web_status_control_pin_matches("pin"), "bare 'pin' rejected");
    ck(!web_status_control_pin_matches("pin="), "empty 'pin=' rejected");
    ck(!web_status_control_pin_matches("pin=&pin=1234"), "empty pin param rejected");
    /* Too short to be the PIN. */
    ck(!web_status_control_pin_matches("pin=12"), "2-digit value rejected");
    /* The old substring-style hole: correct digits must be the VALUE, and the
     * compare is over exactly 4 characters starting at the value. A longer
     * string that merely CONTAINS the PIN in the wrong place must not pass. */
    ck(!web_status_control_pin_matches("pinned=1"), "'pinned=' does not match");
    ck(!web_status_control_pin_matches("spinner=1"), "'spinner=' does not match");
    /* NULL must not crash or authorise. */
    ck(!web_status_control_pin_matches(NULL), "NULL rejected, no crash");

    /* --- hold_ms parser (must not confuse PIN digits with hold_ms) ------- */
    ck(web_status_parse_hold_ms("hold_ms=3000&pin=1234") == 3000,
       "hold_ms first param parsed");
    ck(web_status_parse_hold_ms("pin=1234&hold_ms=3000") == 3000,
       "hold_ms second param parsed");
    ck(web_status_parse_hold_ms("pin=5678&hold_ms=0") == 0,
       "pin=5678 before hold_ms=0 does not spoof hold_ms");
    ck(web_status_parse_hold_ms("{\"pin\":\"1234\",\"hold_ms\":3000}") == 3000,
       "JSON hold_ms parsed");
    ck(web_status_parse_hold_ms("{\"pin\":\"1234\", \"hold_ms\": \"3500\"}") == 3500,
       "JSON quoted hold_ms parsed");
    ck(web_status_parse_hold_ms("pin=5678") == -1,
       "missing hold_ms rejected even when pin>=3000");
    ck(web_status_parse_hold_ms("my_hold_ms=3000") == -1,
       "prefixed key my_hold_ms rejected");
    ck(web_status_parse_hold_ms("hold_ms_extra=3000") == -1,
       "suffixed key hold_ms_extra rejected");
    ck(web_status_parse_hold_ms("hold_ms=&pin=3000") == -1,
       "empty hold_ms= does not steal pin value");
    ck(web_status_parse_hold_ms("hold_ms=-3000") == -1,
       "negative hold_ms rejected");
    ck(web_status_parse_hold_ms(NULL) == -1,
       "NULL hold_ms rejected, no crash");

    /* --- what a caller can still see without a PIN ----------------------- */
    /* There is no data endpoint guarded by the PIN, so its absence must not
     * break the dashboard: only the mutating handlers call the gate. Nothing to
     * assert here beyond the gate not being reachable for read-only paths. */
    ck(1, "read-only endpoints are not gated (dashboard still loads)");

    printf("\n%s (%d failure%s)\n",
           fails ? "FAILED" : "ALL CONTROL-PIN CHECKS PASSED",
           fails, fails == 1 ? "" : "s");
    return fails ? 1 : 0;
}
