/* SPDX-License-Identifier: MIT */
/*
 * The Metal stage (ArcXe 0.9.0): the service Metal looks for, when it may exist and when it goes
 * (kexts/ArcXe/arcxe_metal.h), run against the model's registry, timer and Metal loader; which process the
 * driver bundle gives a device (metal/arcxe_mtl_gate.h); and the reader of a Metal library's container
 * (metal/driver/axm_mtlb.h). Included by test_core.c.
 */

#include <sys/mman.h>
#include <unistd.h>

#include "arcxe_mtl_gate.h"
#include "axm_mtlb.h"
#include "metallib_probe.h"

#define METAL_BUNDLE "/Library/GPUBundles/ArcXeMTLDriver.bundle"
#define S(n) ((u64)(n) * 1000000u)

/* What a process that asks Metal for its devices now would be given: how many, and from which bundle and class. */
static int metal_found(const struct xe_os *os, const char *bundle, const char *cls)
{
    char b[160], c[64];
    const int n = mock_metal_devices(os, b, sizeof(b), c, sizeof(c));

    if (n && (strcmp(b, bundle) || strcmp(c, cls)))
        return -1;
    return n;
}

static void test_metal_service(void)
{
    struct xe_os *os = mock_create();
    const struct arcxe_metal_ops *ops = &mock_metal_ops;
    struct arcxe_metal_service svc;
    struct arcxe_metal m;

    memset(&m, 0, sizeof(m));
    os->metal_processes = 6;                    /* WindowServer, Dock, Finder and the like: they have Metal started */
    os->metal_bundles[0] = METAL_BUNDLE;

    /* what the service is: the class Metal matches, under the driver's own service, with the two properties */
    arcxe_metal_describe(&svc);
    CHECK(!strcmp(svc.class_name, "ArcXeAccelerator") && !strcmp(svc.super_name, "IOAccelerator"));
    CHECK(!strcmp(svc.parent_class, "ArcXe"));
    CHECK(!strcmp(svc.keys[0], "MetalPluginName") && !strcmp(svc.values[0], "ArcXeMTLDriver"));
    CHECK(!strcmp(svc.keys[1], "MetalPluginClassName") && !strcmp(svc.values[1], "ArcXeMTLDevice"));

    /* nothing has been brought up: no service, whatever is asked */
    CHECK(arcxe_metal_request(&m, ops, os, 30, S(1)) == ARCXE_METAL_NOT_ALLOWED);
    CHECK(!m.published && !os->metal_svc.present && m.refused == 1 && !os->metal_timer_armed);
    CHECK(metal_found(os, METAL_BUNDLE, "ArcXeMTLDevice") == 0);
    CHECK(arcxe_metal_seconds_left(&m, S(1)) == 0);
    /* taking away what is not there is not an error and touches nothing */
    CHECK(arcxe_metal_request(&m, ops, os, 0, S(1)) == ARCXE_METAL_OK);
    CHECK(os->metal_withdrawals == 0 && os->metal_bad_withdrawals == 0 && os->metal_timer_cancels == 0);

    /* a bring-up never publishes, and what it leaves decides: the boot's own run allows nothing */
    arcxe_metal_bringup_done(&m, 0, 1, 1);
    CHECK(!m.published && !os->metal_svc.present);
    CHECK(arcxe_metal_request(&m, ops, os, 30, S(1)) == ARCXE_METAL_BOOT_RUN);
    /* ... nor a run by hand without metal=1, or with another number there */
    arcxe_metal_bringup_done(&m, 1, 0, 1);
    CHECK(arcxe_metal_request(&m, ops, os, 30, S(1)) == ARCXE_METAL_NOT_ALLOWED);
    arcxe_metal_bringup_done(&m, 1, 2, 1);
    CHECK(arcxe_metal_request(&m, ops, os, 30, S(1)) == ARCXE_METAL_NOT_ALLOWED);
    /* ... nor one that did not end serving processes */
    arcxe_metal_bringup_done(&m, 1, 1, 0);
    CHECK(arcxe_metal_request(&m, ops, os, 30, S(1)) == ARCXE_METAL_NOT_SERVING);
    CHECK(!m.published && !os->metal_svc.present && m.refused == 5 && os->metal_publishes == 0);
    CHECK(os->metal_notifications == 0);

    /* by hand, metal=1, serving: still nothing until it is asked for, and not for longer than an hour */
    arcxe_metal_bringup_done(&m, 1, 1, 1);
    CHECK(!m.published && !os->metal_svc.present);
    CHECK(arcxe_metal_request(&m, ops, os, ARCXE_METAL_MAX_SECONDS + 1, S(1)) == ARCXE_METAL_TOO_LONG);
    CHECK(!m.published && m.refused == 6);
    /* ... an hour itself is taken */
    CHECK(arcxe_metal_request(&m, ops, os, ARCXE_METAL_MAX_SECONDS, S(1)) == ARCXE_METAL_OK);
    CHECK(m.published && os->metal_timer_when == S(1) + S(ARCXE_METAL_MAX_SECONDS));
    CHECK(arcxe_metal_request(&m, ops, os, 0, S(1)) == ARCXE_METAL_OK);
    CHECK(!m.published && !os->metal_svc.present);
    memset(&m, 0, sizeof(m));
    memset(&os->metal_svc, 0, sizeof(os->metal_svc));
    os->metal_publishes = os->metal_withdrawals = os->metal_notifications = os->metal_terminations = 0;
    os->metal_timer_arms = os->metal_timer_cancels = 0;
    arcxe_metal_bringup_done(&m, 1, 1, 1);

    /* asked for, for 20 s */
    CHECK(arcxe_metal_request(&m, ops, os, 20, S(1)) == ARCXE_METAL_OK);
    CHECK(m.published && os->metal_svc.present && m.publishes == 1 && os->metal_publishes == 1);
    CHECK(!strcmp(os->metal_svc.class_name, "ArcXeAccelerator") && !strcmp(os->metal_svc.super_name, "IOAccelerator"));
    CHECK(!strcmp(os->metal_svc.parent_class, "ArcXe"));
    CHECK(os->metal_timer_armed && os->metal_timer_when == S(21) && m.until_us == S(21));
    CHECK(os->metal_notifications == 6);        /* every process that has Metal started is told */
    CHECK(metal_found(os, METAL_BUNDLE, "ArcXeMTLDevice") == 1);
    CHECK(arcxe_metal_seconds_left(&m, S(1)) == 20);
    CHECK(arcxe_metal_seconds_left(&m, S(20) + 500000) == 1);
    /* Metal makes no device of a service whose bundle is not on the disk */
    os->metal_bundles[0] = NULL;
    CHECK(metal_found(os, METAL_BUNDLE, "ArcXeMTLDevice") == 0);
    /* ... and takes a bundle of that name in the system's own directory first */
    os->metal_bundles[0] = METAL_BUNDLE;
    os->metal_bundles[1] = "/System/Library/Extensions/ArcXeMTLDriver.bundle";
    CHECK(metal_found(os, "/System/Library/Extensions/ArcXeMTLDriver.bundle", "ArcXeMTLDevice") == 1);
    os->metal_bundles[1] = NULL;

    /* its time has not come: nothing happens. A timer that goes off early (the system's, set for another time)
     * finds the service's time not up and is set again for it */
    CHECK(!mock_metal_timer_run(os, &m, S(10)));
    os->metal_timer_when = S(5);
    CHECK(mock_metal_timer_run(os, &m, S(10)));
    CHECK(m.published && os->metal_svc.present && os->metal_timer_armed && os->metal_timer_when == S(21));
    CHECK(m.expiries == 0 && os->metal_withdrawals == 0);

    /* asked for again while it is there: the same service, a new time */
    CHECK(arcxe_metal_request(&m, ops, os, 60, S(15)) == ARCXE_METAL_OK);
    CHECK(m.publishes == 1 && os->metal_publishes == 1 && os->metal_double_publishes == 0);
    CHECK(os->metal_timer_when == S(75) && os->metal_notifications == 6);
    CHECK(!mock_metal_timer_run(os, &m, S(21)));        /* the first time has passed: it stays */
    CHECK(m.published && metal_found(os, METAL_BUNDLE, "ArcXeMTLDevice") == 1);

    /* the time is up: the timer takes it away, and the processes are told */
    CHECK(mock_metal_timer_run(os, &m, S(75)));
    CHECK(!m.published && !os->metal_svc.present && m.expiries == 1 && m.withdrawals == 1);
    CHECK(os->metal_withdrawals == 1 && os->metal_terminations == 6 && !os->metal_timer_armed);
    CHECK(metal_found(os, METAL_BUNDLE, "ArcXeMTLDevice") == 0);
    CHECK(arcxe_metal_seconds_left(&m, S(76)) == 0);
    CHECK(!mock_metal_timer_run(os, &m, S(500)));
    arcxe_metal_timer(&m, ops, os, S(500));             /* a late call of the timer finds nothing to do */
    CHECK(os->metal_bad_withdrawals == 0 && m.withdrawals == 1);

    /* the permission stands until the next bring-up: asked for again, then taken away by hand */
    CHECK(arcxe_metal_request(&m, ops, os, 30, S(100)) == ARCXE_METAL_OK);
    CHECK(m.published && m.publishes == 2 && os->metal_notifications == 12 && os->metal_timer_when == S(130));
    CHECK(arcxe_metal_request(&m, ops, os, 0, S(101)) == ARCXE_METAL_OK);
    CHECK(!m.published && !os->metal_svc.present && m.withdrawals == 2 && m.expiries == 1);
    CHECK(!os->metal_timer_armed && os->metal_timer_cancels == 1);
    CHECK(!mock_metal_timer_run(os, &m, S(131)));
    CHECK(metal_found(os, METAL_BUNDLE, "ArcXeMTLDevice") == 0);

    /* a bring-up begins while it is there: it goes, and so does the permission */
    CHECK(arcxe_metal_request(&m, ops, os, 30, S(200)) == ARCXE_METAL_OK);
    CHECK(m.published && os->metal_svc.present);
    arcxe_metal_reset(&m, ops, os);
    CHECK(!m.published && !os->metal_svc.present && m.withdrawals == 3 && !os->metal_timer_armed);
    CHECK(arcxe_metal_request(&m, ops, os, 30, S(201)) == ARCXE_METAL_NOT_ALLOWED);
    CHECK(!os->metal_svc.present);
    /* ... that bring-up was the boot's: still nothing */
    arcxe_metal_bringup_done(&m, 0, 1, 1);
    CHECK(arcxe_metal_request(&m, ops, os, 30, S(202)) == ARCXE_METAL_BOOT_RUN);
    CHECK(!os->metal_svc.present && os->metal_publishes == 3);
    /* the driver stops with nothing there: nothing is taken out twice */
    arcxe_metal_reset(&m, ops, os);
    CHECK(os->metal_bad_withdrawals == 0 && os->metal_withdrawals == 3);

    /* the registry does not take the service: said so, nothing left behind, no timer running for nothing */
    arcxe_metal_bringup_done(&m, 1, 1, 1);
    os->metal_no_registry = true;
    CHECK(arcxe_metal_request(&m, ops, os, 30, S(300)) == ARCXE_METAL_FAILED);
    CHECK(!m.published && !os->metal_svc.present && m.failed == 1 && !os->metal_timer_armed && m.until_us == 0);
    os->metal_no_registry = false;
    CHECK(arcxe_metal_request(&m, ops, os, 1, S(301)) == ARCXE_METAL_OK);
    CHECK(mock_metal_timer_run(os, &m, S(302)));
    CHECK(!m.published && m.expiries == 2);

    /* a one-shot publish at boot needs no bring-up and grants no later permission */
    memset(&m, 0, sizeof(m));
    os->metal_publishes = os->metal_withdrawals = 0;
    CHECK(arcxe_metal_boot_request(&m, ops, os, 30, S(400)) == ARCXE_METAL_OK);
    CHECK(m.published && os->metal_svc.present && !m.config && !m.manual && !m.serving);
    CHECK(m.publishes == 1 && os->metal_timer_when == S(430));
    CHECK(arcxe_metal_request(&m, ops, os, 30, S(401)) == ARCXE_METAL_NOT_ALLOWED);
    CHECK(mock_metal_timer_run(os, &m, S(430)) && !m.published);
    CHECK(arcxe_metal_boot_request(&m, ops, os, 0, S(431)) == ARCXE_METAL_TOO_LONG);
    CHECK(arcxe_metal_boot_request(&m, ops, os, ARCXE_METAL_MAX_SECONDS + 1, S(431)) == ARCXE_METAL_TOO_LONG);
    os->metal_no_registry = true;
    CHECK(arcxe_metal_boot_request(&m, ops, os, 30, S(432)) == ARCXE_METAL_FAILED && !m.published);
    os->metal_no_registry = false;

    /* the boot experiment's service is kept for the boot: no timer, no expiry, only a withdrawal ends it */
    memset(&m, 0, sizeof(m));
    os->metal_timer_armed = false;
    os->metal_publishes = os->metal_withdrawals = 0;
    {
        const int publishes = os->metal_publishes, arms = os->metal_timer_arms;

        CHECK(arcxe_metal_boot_keep(&m, ops, os) == ARCXE_METAL_OK);
        CHECK(m.published && m.persistent && os->metal_svc.present && !os->metal_timer_armed && m.until_us == 0);
        CHECK(os->metal_publishes == publishes + 1 && os->metal_timer_arms == arms);
        CHECK(arcxe_metal_seconds_left(&m, S(500)) == ARCXE_METAL_SECONDS_PERSISTENT);
        /* a timer call (a late one of an earlier timed service) does not take it away */
        arcxe_metal_timer(&m, ops, os, S(100000));
        CHECK(m.published && os->metal_svc.present && m.expiries == 0);
        /* nobody turns it into a timed one: a request with seconds is refused, even after a bring-up by hand */
        CHECK(arcxe_metal_request(&m, ops, os, 30, S(501)) == ARCXE_METAL_NOT_ALLOWED);
        arcxe_metal_bringup_done(&m, 1, 1, 1);
        CHECK(arcxe_metal_request(&m, ops, os, 30, S(502)) == ARCXE_METAL_BOOT_RUN);
        CHECK(m.published && m.persistent && !os->metal_timer_armed);
        /* kept twice: the same service */
        CHECK(arcxe_metal_boot_keep(&m, ops, os) == ARCXE_METAL_OK && os->metal_publishes == publishes + 1);
        /* withdrawn by a request for 0: gone, and nothing persistent left */
        CHECK(arcxe_metal_request(&m, ops, os, 0, S(503)) == ARCXE_METAL_OK);
        CHECK(!m.published && !m.persistent && !os->metal_svc.present && arcxe_metal_seconds_left(&m, S(503)) == 0);
        /* a timed service that is kept becomes persistent and loses its timer */
        CHECK(arcxe_metal_request(&m, ops, os, 30, S(600)) == ARCXE_METAL_OK && os->metal_timer_armed);
        CHECK(arcxe_metal_boot_keep(&m, ops, os) == ARCXE_METAL_OK && !os->metal_timer_armed && m.persistent);
        /* a reset (a bring-up begins) takes it away like any other */
        arcxe_metal_reset(&m, ops, os);
        CHECK(!m.published && !m.persistent && !os->metal_svc.present && !m.config);
        os->metal_no_registry = true;
        CHECK(arcxe_metal_boot_keep(&m, ops, os) == ARCXE_METAL_FAILED && !m.published && !m.persistent);
        os->metal_no_registry = false;
    }

    /* the config key, as the kext reads it */
#define K(text) arcxe_config_int(text, sizeof(text) - 1, "metal=", 0)
    CHECK(K("level=8\nauto=0\n") == 0);
    CHECK(K("level=8\nauto=0\nmetal=1\n") == 1);
    CHECK(K("level=8\nmetal=0\n") == 0);
    CHECK(K("level=8\nno-metal=1\n") == 0);
#undef K
    /* consuming the one-shot key leaves every other byte and line in place */
    {
        char config[] = "level=2\nmetal-at-boot=1\nauto=0\nmetal-at-boot=0\nmetal=1\nwindowserver-at-boot=1\npipe-at-boot=1\n";
        size_t len = arcxe_config_without(config, sizeof(config) - 1, "metal-at-boot=");
        len = arcxe_config_without(config, len, "windowserver-at-boot=");
        len = arcxe_config_without(config, len, "pipe-at-boot=");
        CHECK(len == sizeof("level=2\nauto=0\nmetal=1\n") - 1);
        CHECK(!memcmp(config, "level=2\nauto=0\nmetal=1\n", len));
        CHECK(arcxe_config_without(config, len, "not-there=") == len);
        CHECK(arcxe_config_without(NULL, 10, "metal-at-boot=") == 0);
    }

    CHECK(os->metal_double_publishes == 0 && os->metal_bad_withdrawals == 0);
    CHECK((u32)os->metal_publishes == m.publishes && (u32)os->metal_withdrawals == m.withdrawals);
    mock_destroy(os);
}

#undef S
#undef METAL_BUNDLE

/* Which process gets a Metal device from the driver bundle (metal/arcxe_mtl_gate.h). */
static void test_metal_gate(void)
{
#define D(name, env, list) arcxe_gate_decide(name, env, list, list ? strlen(list) : 0)
    static const char list[] = "# processes that may have an ArcXe Metal device\n\narcxe-metal\n  spaced-out \t\r\nlast";

    /* nobody asked: no */
    CHECK(D("Finder", NULL, NULL) == ARCXE_GATE_NOT_ASKED && !arcxe_gate_yes(D("Finder", NULL, NULL)));
    CHECK(D("Finder", NULL, list) == ARCXE_GATE_NOT_ASKED);
    CHECK(D("Finder", "", list) == ARCXE_GATE_NOT_ASKED);
    CHECK(D("Finder", "yes", list) == ARCXE_GATE_NOT_ASKED);        /* only "1" asks */
    CHECK(D("Finder", "10", list) == ARCXE_GATE_NOT_ASKED);
    CHECK(D(NULL, "1", list) == ARCXE_GATE_NO_NAME && D("", "1", list) == ARCXE_GATE_NO_NAME);
    CHECK(!arcxe_gate_yes(ARCXE_GATE_NO_NAME) && !arcxe_gate_yes(ARCXE_GATE_ENV_OFF));
    /* the environment asks, or forbids */
    CHECK(D("mtltest", "1", NULL) == ARCXE_GATE_ENV_ON && arcxe_gate_yes(D("mtltest", "1", NULL)));
    CHECK(D("arcxe-metal", "0", list) == ARCXE_GATE_ENV_OFF);       /* 0 beats the list */
    /* the list asks: whole lines only, comments and blank lines passed over, blanks around a name dropped */
    CHECK(D("arcxe-metal", NULL, list) == ARCXE_GATE_LISTED && arcxe_gate_yes(ARCXE_GATE_LISTED));
    CHECK(D("spaced-out", NULL, list) == ARCXE_GATE_LISTED);
    CHECK(D("last", NULL, list) == ARCXE_GATE_LISTED);              /* a last line without a newline */
    CHECK(D("arcxe", NULL, list) == ARCXE_GATE_NOT_ASKED);          /* the start of a name is not the name */
    CHECK(D("arcxe-metal2", NULL, list) == ARCXE_GATE_NOT_ASKED);
    CHECK(D("metal", NULL, list) == ARCXE_GATE_NOT_ASKED);
    CHECK(D("# processes that may have an ArcXe Metal device", NULL, list) == ARCXE_GATE_NOT_ASKED);
    CHECK(D("processes", NULL, list) == ARCXE_GATE_NOT_ASKED);
    /* a line that ends in a star: every name that begins with what stands before it, and no other pattern */
    {
        static const char stars[] = "# browsers\nGoogle Chrome Helper*\n  Chromium Helper (GPU)* \r\nexact\n";

        CHECK(D("Google Chrome Helper", NULL, stars) == ARCXE_GATE_LISTED);
        CHECK(D("Google Chrome Helper (GPU)", NULL, stars) == ARCXE_GATE_LISTED);
        CHECK(D("Google Chrome Helper (Renderer)", NULL, stars) == ARCXE_GATE_LISTED);
        CHECK(D("Google Chrome", NULL, stars) == ARCXE_GATE_NOT_ASKED);        /* shorter than the prefix */
        CHECK(D("Google Chrome Helpe", NULL, stars) == ARCXE_GATE_NOT_ASKED);
        CHECK(D("xGoogle Chrome Helper", NULL, stars) == ARCXE_GATE_NOT_ASKED); /* a prefix, not a part */
        CHECK(D("google chrome helper", NULL, stars) == ARCXE_GATE_NOT_ASKED);  /* by the letter */
        CHECK(D("Chromium Helper (GPU)", NULL, stars) == ARCXE_GATE_LISTED);    /* blanks around the line dropped */
        CHECK(D("Chromium Helper", NULL, stars) == ARCXE_GATE_NOT_ASKED);
        CHECK(D("exact", NULL, stars) == ARCXE_GATE_LISTED && D("exactly", NULL, stars) == ARCXE_GATE_NOT_ASKED);
        CHECK(D("Google Chrome Helper*", NULL, stars) == ARCXE_GATE_LISTED);    /* (a name with a star in it begins so too) */
        CHECK(D("Finder", NULL, "Fin*er\n") == ARCXE_GATE_NOT_ASKED);           /* a star in the middle is a letter */
        CHECK(D("Fin*er", NULL, "Fin*er\n") == ARCXE_GATE_LISTED);
        CHECK(D("Finder", NULL, "#Fin*\n") == ARCXE_GATE_NOT_ASKED);            /* a comment is a comment */
        CHECK(D("Finder", "0", "Fin*\n") == ARCXE_GATE_ENV_OFF);                /* 0 beats a starred line too */
        CHECK(D("WindowServer", NULL, "Window*\n") == ARCXE_GATE_WINDOWSERVER); /* and WindowServer is never on a list */
        CHECK(D("WindowServer", NULL, "*\n") == ARCXE_GATE_WINDOWSERVER);
        /* a star alone: every process that has a name */
        CHECK(D("Finder", NULL, "*\n") == ARCXE_GATE_EVERYONE && D("*", NULL, "*\n") == ARCXE_GATE_EVERYONE);
        CHECK(arcxe_gate_yes(ARCXE_GATE_EVERYONE) && arcxe_gate_by_list(ARCXE_GATE_EVERYONE) &&
              arcxe_gate_by_list(ARCXE_GATE_LISTED) && !arcxe_gate_by_list(ARCXE_GATE_ENV_ON) &&
              !arcxe_gate_by_list(ARCXE_GATE_WINDOWSERVER_ONCE) && !arcxe_gate_by_list(ARCXE_GATE_EXCLUDED));
        CHECK(D("Finder", NULL, "  * \r\n") == ARCXE_GATE_EVERYONE);              /* blanks around the star */
        CHECK(D("Finder", NULL, "Finder\n*\n") == ARCXE_GATE_LISTED);             /* named and everyone: named */
        CHECK(D("Finder", NULL, "*\nFin*\n") == ARCXE_GATE_LISTED);
        CHECK(D("Finder", NULL, "**\n") == ARCXE_GATE_NOT_ASKED);                 /* a prefix "*", not the star alone */
        CHECK(D("*x", NULL, "**\n") == ARCXE_GATE_LISTED);
        CHECK(D("Finder", NULL, "#*\n") == ARCXE_GATE_NOT_ASKED);
        CHECK(arcxe_gate_decide("Finder", NULL, "x\n*\n", 2) == ARCXE_GATE_NOT_ASKED); /* a star beyond the length */
    }
    /* a line that begins with '!' takes a process off, wherever it stands and whatever else names the process */
    {
        static const char every[] = "# every program\n*\n!loginwindow\n! SecurityAgent \r\n!com.apple.dock*\n";

        CHECK(D("Finder", NULL, every) == ARCXE_GATE_EVERYONE);
        CHECK(D("loginwindow", NULL, every) == ARCXE_GATE_EXCLUDED && !arcxe_gate_yes(ARCXE_GATE_EXCLUDED));
        CHECK(D("SecurityAgent", NULL, every) == ARCXE_GATE_EXCLUDED);             /* blanks after the '!' and around */
        CHECK(D("com.apple.dock.extra", NULL, every) == ARCXE_GATE_EXCLUDED);      /* a prefix */
        CHECK(D("com.apple.dock", NULL, every) == ARCXE_GATE_EXCLUDED);
        CHECK(D("com.apple.doc", NULL, every) == ARCXE_GATE_EVERYONE);
        CHECK(D("loginwindow2", NULL, every) == ARCXE_GATE_EVERYONE);              /* by its whole name */
        CHECK(D("loginwindo", NULL, every) == ARCXE_GATE_EVERYONE);
        CHECK(D("!loginwindow", NULL, every) == ARCXE_GATE_EVERYONE);              /* the '!' is not part of a name */
        CHECK(D("Finder", NULL, "!Finder\n*\n") == ARCXE_GATE_EXCLUDED);          /* the order does not matter */
        CHECK(D("Finder", NULL, "Finder\n!Finder\n") == ARCXE_GATE_EXCLUDED);     /* off beats named */
        CHECK(D("Finder", NULL, "Fin*\n!Finder\n") == ARCXE_GATE_EXCLUDED);
        CHECK(D("Finder", NULL, "Finder\n!Fin*\n") == ARCXE_GATE_EXCLUDED);
        CHECK(D("Finder", NULL, "!Finder\n") == ARCXE_GATE_EXCLUDED);              /* off with nothing else: still no */
        CHECK(D("Dock", NULL, "!Finder\n") == ARCXE_GATE_NOT_ASKED);
        CHECK(D("Finder", NULL, "*\n!*\n") == ARCXE_GATE_EXCLUDED);                /* "!*": everyone off */
        CHECK(D("Finder", NULL, "*\n!\n! \n") == ARCXE_GATE_EVERYONE);            /* a '!' alone names nobody */
        CHECK(D("Finder", NULL, "*\n#!Finder\n") == ARCXE_GATE_EVERYONE);          /* a comment is a comment */
        CHECK(D("Finder", NULL, "*\n!!Finder\n") == ARCXE_GATE_EVERYONE);          /* one '!', no more */
        CHECK(D("!Finder", NULL, "*\n!!Finder\n") == ARCXE_GATE_EXCLUDED);
        /* the environment still decides first: 1 is a device for a process the list takes off, 0 none for any */
        CHECK(D("loginwindow", "1", every) == ARCXE_GATE_ENV_ON);
        CHECK(D("Finder", "0", every) == ARCXE_GATE_ENV_OFF);
        CHECK(D("WindowServer", NULL, every) == ARCXE_GATE_WINDOWSERVER);
        /* only what the length covers: an exclusion beyond it is not there (why a list that was not read to its
         * end is not believed at all: arcxe_mtl_gate_file.h, ARCXE_GATE_LIST_TOO_LONG) */
        CHECK(arcxe_gate_decide("loginwindow", NULL, every, 18) == ARCXE_GATE_EVERYONE);
        CHECK(arcxe_gate_lines(every, sizeof(every) - 1, "loginwindow") == (ARCXE_GATE_LINE_STAR | ARCXE_GATE_LINE_NOT));
        CHECK(arcxe_gate_lines("Finder\nFin*\n*\n", 14, "Finder") == (ARCXE_GATE_LINE_NAMED | ARCXE_GATE_LINE_STAR));
        CHECK(arcxe_gate_lines(NULL, 5, "Finder") == 0 && arcxe_gate_lines("Finder\n", 0, "Finder") == 0);
        CHECK(arcxe_gate_listed(every, sizeof(every) - 1, "Finder") && !arcxe_gate_listed(every, sizeof(every) - 1, "loginwindow"));
        CHECK(D("", NULL, "*\n") == ARCXE_GATE_NO_NAME && D(NULL, NULL, "*\n") == ARCXE_GATE_NO_NAME);
        /* only what the length covers: a star beyond it is not there, and a prefix cut short is a name */
        CHECK(arcxe_gate_decide("Finder", NULL, "Fin*\n", 3) == ARCXE_GATE_NOT_ASKED);
        CHECK(arcxe_gate_decide("Fin", NULL, "Fin*\n", 3) == ARCXE_GATE_LISTED);
        CHECK(arcxe_gate_decide("Finder", NULL, "Fin*\n", 4) == ARCXE_GATE_LISTED);
    }
    /* a list that is shorter than its text says: only what the length covers */
    CHECK(arcxe_gate_decide("arcxe-metal", NULL, "arcxe-metal\n", 5) == ARCXE_GATE_NOT_ASKED);
    CHECK(arcxe_gate_decide("arcxe", NULL, "arcxe-metal\n", 5) == ARCXE_GATE_LISTED);
    /* WindowServer: never, whatever asks for it */
    CHECK(D("WindowServer", NULL, NULL) == ARCXE_GATE_WINDOWSERVER);
    CHECK(D("WindowServer", "1", "WindowServer\n") == ARCXE_GATE_WINDOWSERVER);
    CHECK(!arcxe_gate_yes(D("WindowServer", "1", "WindowServer\n")));
    CHECK(D("WindowServerX", "1", NULL) == ARCXE_GATE_ENV_ON);      /* another program, by its whole name */
    CHECK(D("WindowServe", "1", NULL) == ARCXE_GATE_ENV_ON);
#undef D
    /* code is loaded only from a file nobody but its owner can write, and that owner is root or the process's user */
    CHECK(arcxe_gate_code_ok(1, 0, 0755, 501) && arcxe_gate_code_ok(1, 0, 0755, 0));
    CHECK(arcxe_gate_code_ok(1, 501, 0755, 501));           /* the user's own build, in the user's own process */
    CHECK(!arcxe_gate_code_ok(1, 501, 0755, 0));            /* ... but not in root's */
    CHECK(!arcxe_gate_code_ok(1, 502, 0755, 501));          /* nor another user's file */
    CHECK(!arcxe_gate_code_ok(1, 0, 0775, 501) && !arcxe_gate_code_ok(1, 0, 0757, 501));    /* writable by others */
    CHECK(!arcxe_gate_code_ok(0, 0, 0755, 501));            /* not a regular file */
    /* the list of processes is believed only as root's own file */
    CHECK(arcxe_gate_list_ok(1, 0, 0644) && arcxe_gate_list_ok(1, 0, 0600));
    CHECK(!arcxe_gate_list_ok(1, 501, 0644) && !arcxe_gate_list_ok(1, 0, 0664) && !arcxe_gate_list_ok(1, 0, 0646));
    CHECK(!arcxe_gate_list_ok(0, 0, 0644));
}

/*
 * The reader of a Metal library's container (metal/driver/axm_mtlb.h), on a library Apple's compiler made
 * (metallib_probe.h) and on what is left of it when it is cut short or damaged. A damaged library must be
 * refused or read within its bounds: the copy the reader is given ends at a page that cannot be read, so a read
 * beyond it ends the test program.
 */
static u8 *guarded_copy(const u8 *data, size_t len, void **base, size_t *mapped)
{
    const size_t page = (size_t)getpagesize(), body = (len + page - 1) / page * page;
    u8 *p = mmap(NULL, body + page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);

    if (p == MAP_FAILED)
        return NULL;
    mprotect(p + body, page, PROT_NONE);
    *base = p;
    *mapped = body + page;
    if (len)
        memcpy(p + body - len, data, len);
    return p + body - len;
}

/* What the reader makes of len bytes: -1 refused, else the number of functions, each inside the bytes. */
static int mtlb_read(const u8 *data, size_t len, struct axm_mtlb_function *first_two)
{
    struct axm_mtlb_function *f = NULL;
    unsigned int n = 0, i;
    char err[160] = "";
    void *base = NULL;
    size_t mapped = 0;
    u8 *copy = guarded_copy(data, len, &base, &mapped);
    int ret;

    if (!copy)
        return -2;
    ret = axm_mtlb_functions(copy, len, &f, &n, err, sizeof(err));
    if (ret) {
        ret = (f || n || !err[0]) ? -3 : -1;        /* refused: nothing handed out, and a reason given */
    } else {
        ret = (int)n;
        for (i = 0; i < n; i++) {
            if (f[i].bitcode > len || f[i].size > len - f[i].bitcode || !f[i].size || !memchr(f[i].name, 0, sizeof(f[i].name)))
                ret = -4;                           /* a function outside the library, or a name without an end */
            if (first_two && i < 2)
                first_two[i] = f[i];
        }
        free(f);
    }
    munmap(base, mapped);
    return ret;
}

static size_t put_field(u8 *p, const char *tag, const void *value, u16 size)
{
    memcpy(p, tag, 4);
    p[4] = (u8)size;
    p[5] = (u8)(size >> 8);
    if (size)
        memcpy(p + 6, value, size);
    return 6u + size;
}

/*
 * A library of this test's own making, of one function, with the list of functions at its very end, so that a
 * reader that looks beyond the list looks beyond the library. tail says how the entry ends:
 */
enum { TINY_WHOLE, TINY_NO_ENDT, TINY_FIELD_HEADER_ONLY, TINY_TAG_ONLY };

static size_t tiny_lib(u8 *lib, const char *name, u16 name_size, u64 bitcode_size, int tail)
{
    static const u8 zeros[24];
    const u8 kind = 1;
    u8 *e = lib + 108, *p = e + 4;
    u8 md[8];
    size_t len, i;

    memset(lib, 0, 104);
    memcpy(lib, "MTLB", 4);
    lib[24] = 104;                              /* the function list */
    lib[72] = 88;                               /* the bitcode: 16 bytes */
    lib[80] = 16;
    lib[88] = 0xde; lib[89] = 0xc0; lib[90] = 0x17; lib[91] = 0x0b;
    lib[104] = 1; lib[105] = lib[106] = lib[107] = 0;       /* one function */
    for (i = 0; i < 8; i++)
        md[i] = (u8)(bitcode_size >> (8 * i));
    p += put_field(p, "NAME", name, name_size);
    p += put_field(p, "TYPE", &kind, 1);
    p += put_field(p, "OFFT", zeros, 24);
    if (tail == TINY_FIELD_HEADER_ONLY) {
        p += put_field(p, "MDSZ", NULL, 0);
        p[-2] = 64;                             /* a field of 64 bytes, says its header; the entry ends here */
    } else if (tail == TINY_TAG_ONLY) {
        memcpy(p, "MDSZ", 4);
        p += 4;
    } else {
        p += put_field(p, "MDSZ", md, 8);
        if (tail == TINY_WHOLE) {
            memcpy(p, "ENDT", 4);
            p += 4;
        }
    }
    len = (size_t)(p - lib);
    e[0] = (u8)(len - 108); e[1] = (u8)((len - 108) >> 8); e[2] = e[3] = 0;
    lib[32] = (u8)(len - 108); lib[33] = (u8)((len - 108) >> 8);
    return len;
}

static void test_metal_library(void)
{
    static u8 lib[sizeof(metallib_probe)];
    const size_t len = sizeof(metallib_probe);
    struct axm_mtlb_function f[2];
    size_t cut, i;
    int refused = 0, bad = 0, read_ok = 0;

    /* as Apple's compiler wrote it: two functions, their names, kinds and bitcode */
    memset(f, 0, sizeof(f));
    CHECK(mtlb_read(metallib_probe, len, f) == 2);
    CHECK(!strcmp(f[0].name, "vs") && f[0].type == 0 && f[0].size == 2976);
    CHECK(!strcmp(f[1].name, "fs") && f[1].type == 1 && f[1].size == 2976);
    /* (the bitcode of the two is the library's bytes 462 to 6414; what follows it is not the reader's business) */
    CHECK(f[0].bitcode == 462 && f[1].bitcode == f[0].bitcode + 2976 && f[1].bitcode + f[1].size == 6414);
    /* each is LLVM bitcode in its wrapper */
    CHECK(f[0].bitcode + 4 <= len && axm_rd32(metallib_probe + f[0].bitcode) == 0x0b17c0deu);
    CHECK(f[1].bitcode + 4 <= len && axm_rd32(metallib_probe + f[1].bitcode) == 0x0b17c0deu);

    /* cut short at every length: refused as long as any of the bitcode is missing, and never read beyond its end */
    for (cut = 0; cut < len; cut++) {
        const int r = mtlb_read(metallib_probe, cut, NULL);

        refused += r == -1;
        read_ok += r == 2 && cut >= 6414;
        bad += r != -1 && !(r == 2 && cut >= 6414);
    }
    CHECK(refused == 6414 && read_ok == (int)len - 6414 && bad == 0);
    read_ok = 0;

    /* not a library at all */
    memcpy(lib, metallib_probe, len);
    lib[0] = 'X';
    CHECK(mtlb_read(lib, len, NULL) == -1);
    memset(lib, 0, len);
    CHECK(mtlb_read(lib, len, NULL) == -1);
    memset(lib, 0xff, len);
    CHECK(mtlb_read(lib, len, NULL) == -1);

    /* every byte of the header and of the function list set to 0, to 0xff and with its top bit turned: whatever
     * the reader makes of it, it is refused or lies inside the library */
    refused = bad = 0;
    for (i = 0; i < 462; i++) {
        static const u8 how[3] = { 0x00, 0xff, 0x80 };
        unsigned int h;

        for (h = 0; h < 3; h++) {
            int r;

            memcpy(lib, metallib_probe, len);
            lib[i] = h == 2 ? (u8)(lib[i] ^ 0x80) : how[h];
            if (lib[i] == metallib_probe[i])
                continue;
            r = mtlb_read(lib, len, NULL);
            refused += r == -1;
            read_ok += r >= 0;
            bad += r < -1;
        }
    }
    CHECK(bad == 0);
    CHECK(refused > 100 && read_ok > 100);      /* both happen: bytes that matter, and bytes that do not */

    /* the damage that would matter most, one at a time */
    memcpy(lib, metallib_probe, len);
    lib[24 + 7] = 0x7f;                         /* the function list far outside */
    CHECK(mtlb_read(lib, len, NULL) == -1);
    memcpy(lib, metallib_probe, len);
    lib[80] = 0xff; lib[81] = 0xff; lib[82] = 0xff; lib[83] = 0xff;    /* a bitcode part larger than the library */
    CHECK(mtlb_read(lib, len, NULL) == -1);
    memcpy(lib, metallib_probe, len);
    lib[88] = 0xff; lib[89] = 0xff;             /* 65,535 functions in a list of two */
    CHECK(mtlb_read(lib, len, NULL) == -1);
    memcpy(lib, metallib_probe, len);
    lib[92] = 0xff; lib[93] = 0xff;             /* the first entry longer than the list */
    CHECK(mtlb_read(lib, len, NULL) == -1);
    /* a function list that begins in the library's last bytes */
    for (i = 1; i <= 3; i++) {
        memcpy(lib, metallib_probe, len);
        lib[24] = (u8)(len - i); lib[25] = (u8)((len - i) >> 8);
        CHECK(mtlb_read(lib, len, NULL) == -1);
    }

    /* a library made here, with its function list at the very end */
    {
        static const char long_name[200] = "a-name-that-is-longer-than-the-reader-has-room-for";
        static char full_name[128];
        struct axm_mtlb_function g[2];
        size_t n;

        memset(g, 0, sizeof(g));
        n = tiny_lib(lib, "one", 4, 16, TINY_WHOLE);
        CHECK(mtlb_read(lib, n, g) == 1 && !strcmp(g[0].name, "one") && g[0].type == 1 && g[0].bitcode == 88 && g[0].size == 16);
        CHECK(mtlb_read(lib, n - 1, NULL) == -1 && mtlb_read(lib, n - 4, NULL) == -1);
        /* without its end mark the entry still has all it needs */
        n = tiny_lib(lib, "one", 4, 16, TINY_NO_ENDT);
        CHECK(mtlb_read(lib, n, NULL) == 1);
        /* two functions, says the count; there is one, and the library ends with it */
        n = tiny_lib(lib, "one", 4, 16, TINY_WHOLE);
        lib[104] = 2;
        CHECK(mtlb_read(lib, n, NULL) == -1);
        /* ... and a list that says it is four bytes longer than it is, which still lies inside the library */
        lib[32] = (u8)(lib[32] + 4);
        CHECK(mtlb_read(lib, n, NULL) == -1);
        /* a field whose value would lie beyond its entry, and a field of which only the tag is there */
        n = tiny_lib(lib, "one", 4, 16, TINY_FIELD_HEADER_ONLY);
        CHECK(mtlb_read(lib, n, NULL) == -1);
        n = tiny_lib(lib, "one", 4, 16, TINY_TAG_ONLY);
        CHECK(mtlb_read(lib, n, NULL) == -1);
        /* names: without an end, as long as the place for it and without an end, longer than the place */
        n = tiny_lib(lib, "one", 3, 16, TINY_WHOLE);
        CHECK(mtlb_read(lib, n, NULL) == -1);
        memset(full_name, 'n', sizeof(full_name));
        n = tiny_lib(lib, full_name, sizeof(full_name), 16, TINY_WHOLE);
        CHECK(mtlb_read(lib, n, NULL) == -1);
        full_name[127] = 0;
        n = tiny_lib(lib, full_name, sizeof(full_name), 16, TINY_WHOLE);
        CHECK(mtlb_read(lib, n, g) == 1 && strlen(g[0].name) == 127);
        n = tiny_lib(lib, long_name, sizeof(long_name), 16, TINY_WHOLE);
        CHECK(mtlb_read(lib, n, NULL) == -1);
        /* a function with no bitcode, and one with more than the library has */
        n = tiny_lib(lib, "one", 4, 0, TINY_WHOLE);
        CHECK(mtlb_read(lib, n, NULL) == -1);
        n = tiny_lib(lib, "one", 4, 17, TINY_WHOLE);
        CHECK(mtlb_read(lib, n, NULL) == -1);
    }
}
