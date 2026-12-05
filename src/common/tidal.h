/*
 * Tidal - a real-time ventilator control stack for QNX OS 8.0
 * Shared definitions: shared-memory layout, devctl commands, message formats.
 *
 * Research / education demo. Not a medical device.
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef TIDAL_H
#define TIDAL_H

#include <stdint.h>
#include <stdatomic.h>
#include <devctl.h>
#include <sys/iomsg.h>

#define TIDAL_HW_PATH       "/dev/tidal/hw"      /* resource manager published by lungsim */
#define TIDAL_HWREGS_NAME   "/tidal_hwregs"      /* the simulated hardware's registers (tidal-plant) */
#define TIDAL_SHM_NAME      "/tidal_state"       /* shared state + telemetry ring */
#define TIDAL_VENT_NAME     "tidal/vent"         /* name_attach() of ventd (settings) */
#define TIDAL_GUARD_NAME    "tidal/guard"        /* name_attach() of the safety guard */
#define TIDAL_GUARD_LAB_NAME "tidal/guard-lab"   /* fault-lab requests, served by a separate guard thread */

#define TIDAL_PERIOD_NS     1000000LL            /* 1 kHz control loop */
#define TIDAL_HZ            1000

/* Thread priorities (SCHED_FIFO). Higher = more urgent. */
#define PRIO_PLANT          60   /* simulated hardware (sensor/actuator emulation) */
#define PRIO_GUARD          55   /* independent safety supervisor */
#define PRIO_CONTROL        50   /* ventd 1 kHz control loop */
#define PRIO_ALARM          30   /* ventd alarm evaluation */
#define PRIO_SETTINGS       20   /* ventd settings server (inherits client prio) */
#define PRIO_WEB            12   /* dashboard / telemetry */
#define PRIO_STORM          10   /* load generator (SCHED_RR) */
#define PRIO_DEGRADED       10   /* "what if" mode: control loop shares priority with the load */

/* ---- Actuator ownership (arbitrated inside the hw resource manager) ---- */
enum tidal_owner { OWNER_NONE = 0, OWNER_VENTD = 1, OWNER_GUARD = 2 };

/* ---- Fault injection into the simulated plant ---- */
enum tidal_fault {
    FAULT_NONE        = 0,
    FAULT_DISCONNECT  = 1,  /* patient circuit disconnected: huge leak */
    FAULT_OCCLUSION   = 2,  /* kinked tube: very high resistance */
    FAULT_SENSOR_STUCK= 3,  /* pressure sensor freezes at last value */
};

/* ---- devctl() interface of /dev/tidal/hw ---- */
typedef struct {
    uint32_t owner;          /* who is commanding (enum tidal_owner) */
    uint32_t seq;            /* command sequence number */
    float    blower_cmh2o;   /* blower pressure command */
    float    exhale_open;    /* 0..1 exhalation valve opening */
} tidal_cmd_t;

typedef struct {
    uint64_t t_ns;           /* plant time of sample (CLOCK_MONOTONIC) */
    uint32_t seq_applied;    /* last command sequence the plant accepted */
    uint32_t owner;          /* current owner */
    float    paw_cmh2o;      /* airway pressure sensor */
    float    flow_lpm;       /* proximal flow sensor (+ = into patient) */
    float    blower_actual;  /* actual blower pressure after motor lag */
    uint32_t rejected;       /* commands rejected (wrong owner) */
} tidal_sample_t;

typedef struct {             /* bidirectional: command in, sample out */
    tidal_cmd_t    cmd;
    tidal_sample_t out;
} tidal_xfer_t;

typedef struct {
    float r_cmh2o_lps;       /* airway resistance  cmH2O/(L/s) */
    float c_ml_cmh2o;        /* compliance mL/cmH2O */
    float effort_cmh2o;      /* spontaneous effort amplitude (0 = sedated) */
    float effort_bpm;        /* spontaneous breathing rate */
    uint32_t fault;          /* enum tidal_fault */
} tidal_patient_t;

#define DCMD_TIDAL_XFER        __DIOTF(_DCMD_MISC, 0x31, tidal_xfer_t)
typedef struct {             /* DCMD_TIDAL_SET_OWNER payload */
    uint32_t owner;          /* enum tidal_owner */
    int32_t  ventd_pid;      /* when owner == OWNER_VENTD: the only pid the driver will accept */
} tidal_owner_t;

#define DCMD_TIDAL_SET_OWNER   __DIOT (_DCMD_MISC, 0x32, tidal_owner_t)
#define DCMD_TIDAL_SET_PATIENT __DIOT (_DCMD_MISC, 0x33, tidal_patient_t)
#define DCMD_TIDAL_GET_PATIENT __DIOF (_DCMD_MISC, 0x34, tidal_patient_t)
/* The guard registers itself once; the driver remembers the caller's pid (from
 * the kernel, ctp->info.pid) and only that process may move ownership.
 * Registration needs a write-mode open and effective uid 0 (checked with the
 * kernel's credentials of the caller); every command that changes the plant
 * needs a write-mode open. */
#define DCMD_TIDAL_REGISTER_GUARD __DION(_DCMD_MISC, 0x35)

/* ---- Registers of the simulated hardware ----
 * tidal-plant is the hardware: blower motor, sensors and the patient's lung.
 * It is a separate process so that the driver (lungsim) can crash and be
 * restarted while the blower and the patient carry on, as they would with a
 * real board. Only root can map this (0600); only the driver writes commands.
 * Like a real motor controller, the plant stops the blower if no command has
 * been written for 100 ms (hardware watchdog). */
typedef struct {
    uint32_t magic;
#define TIDAL_HWREGS_MAGIC 0x7d1a2001u
    _Atomic uint32_t cmd_bits;       /* blower command, float bits (driver writes) */
    _Atomic uint64_t cmd_ns;         /* time of the last command write */
    _Atomic uint32_t pat_seq;        /* seqlock for pat (odd = being written) */
    tidal_patient_t  pat;            /* simulated patient and circuit faults */
    _Atomic uint32_t s_seq;          /* seqlock for the sensor block */
    float paw, flow, pb;             /* sensors: airway pressure, flow, blower actual */
    uint64_t t_ns;                   /* sample time */
} tidal_hwregs_t;

/* ---- Ventilator settings (pressure-controlled, assist/control) ---- */
typedef struct {
    float pinsp_cmh2o;       /* inspiratory pressure above PEEP */
    float peep_cmh2o;
    float rate_bpm;          /* backup / mandatory rate */
    float ti_s;              /* inspiratory time */
    float trigger_lpm;       /* flow trigger sensitivity */
    float rise_ms;           /* pressure rise time */
    float alarm_ppeak;       /* high-pressure alarm limit */
    float alarm_vt_low_ml;   /* low tidal volume alarm */
    float apnea_s;           /* apnea alarm interval */
} tidal_settings_t;

/* ---- Alarms (bit mask) ---- */
enum {
    ALM_HIGH_PRESSURE = 1u << 0,
    ALM_LOW_VT        = 1u << 1,
    ALM_APNEA         = 1u << 2,
    ALM_DISCONNECT    = 1u << 3,
    ALM_OCCLUSION     = 1u << 4,
    ALM_SENSOR        = 1u << 5,
    ALM_CONTROLLER    = 1u << 6,   /* guard took over: controller missed deadline / died */
    ALM_DRIVER        = 1u << 7,   /* blower driver (lungsim) died or hung; guard restarted it */
    ALM_NO_VENT       = 1u << 8,   /* nobody is commanding the blower (guard disarmed, controller silent) */
};

/* ---- Telemetry ring (written by ventd or guard at 1 kHz, read by web) ---- */
typedef struct {
    uint64_t t_ns;
    float paw, flow, vol_ml, target;
    uint16_t phase;          /* 0 = exp, 1 = insp */
    uint16_t owner;
    uint32_t alarms;
    uint32_t lat_ns;         /* period jitter of this control cycle */
} tidal_frame_t;

#define TIDAL_RING 8192      /* ~8 s of 1 kHz frames, power of two */
#define LAT_BUCKETS 64       /* jitter histogram, 1 bucket = 8 us, last = overflow */
#define LAT_BUCKET_NS 8000

typedef struct {
    uint32_t magic;
#define TIDAL_MAGIC 0x7d1a1001u
    uint32_t version;

    /* settings mirror for display (ventd and the guard each keep their own
     * validated copy; nothing reads this back to control the blower) */
    tidal_settings_t settings;
    _Atomic uint32_t settings_gen;

    /* process bookkeeping */
    _Atomic int32_t ventd_pid;    /* display only: authority lives inside lungsim */
    _Atomic int32_t guard_pid;
    _Atomic int32_t lungsim_pid;
    _Atomic uint32_t owner;           /* mirrored from hw for display */
    _Atomic uint32_t takeovers;
    _Atomic uint32_t restarts;
    _Atomic uint64_t last_takeover_ns;
    _Atomic uint64_t last_handback_ns;
    _Atomic uint32_t last_gap_us;     /* actuator gap of the last handover: previous owner's last
                                       * command -> new owner's first command (measured in lungsim) */
    _Atomic uint32_t handovers;       /* number of measured handovers */
    _Atomic uint32_t guard_tick_max_us; /* longest interval between the guard's own 1 kHz ticks
                                       * since the last stats reset (a long one = the VM was paused) */
    char takeover_why[48];            /* reason for the last takeover (guard writes, web reads) */

    /* breath state shared so a restarted controller resumes the same breath */
    _Atomic uint64_t breath_start_ns;
    _Atomic uint32_t breath_phase;    /* 0 exp, 1 insp */
    _Atomic uint32_t breath_count;
    _Atomic uint32_t breath_triggered;/* last breath was patient-triggered */
    float last_blower_cmd;            /* for bumpless restart */
    float integ;                      /* PI integrator state */
    float vol_disp;                   /* displayed volume since breath start (owner integrates) */

    /* per-breath results */
    float vt_ml, ppeak, peep_meas, rr_meas;   /* vt_ml = exhaled tidal volume (VTe) */
    float vti_ml;                             /* inspired tidal volume (VTi) */
    _Atomic uint32_t driving;                 /* who is really commanding: 0 nobody, 1 ventd, 2 guard */

    /* alarm state */
    _Atomic uint32_t alarms;
    _Atomic uint32_t alarms_latched;

    /* timing statistics of the 1 kHz loop */
    _Atomic uint64_t cycles;
    _Atomic uint64_t deadline_miss;   /* cycles whose period jitter exceeded 500 us */
    _Atomic uint64_t skipped;         /* timer ticks that never arrived (hypervisor) */
    _Atomic uint32_t lat_max_ns;
    _Atomic uint32_t exec_max_ns;
    _Atomic uint64_t lat_hist[LAT_BUCKETS];
    _Atomic uint32_t storm_threads;   /* active load-generator threads */
    _Atomic uint32_t ctl_prio;        /* priority the control loop is actually running at */
    _Atomic uint32_t want_prio;       /* priority the guard last imposed (display only; ventd never reads it) */
    _Atomic uint32_t guard_armed;     /* 1 = guard supervises; 0 = demo of what happens without it */
    _Atomic uint32_t guard_state;     /* 0 monitoring, 1 backup ventilation, 2 waiting for handback */
    _Atomic uint64_t stats_reset_ns;
    _Atomic uint64_t period_ps;       /* measured timer period, picoseconds */
    _Atomic int32_t  ctl_tid;         /* ventd's control thread id (guard demotes it from outside with SchedSet) */

    /* driver (lungsim) and hardware (tidal-plant) */
    _Atomic uint32_t driver_gen;      /* +1 each time a driver instance has published /dev/tidal/hw */
    _Atomic uint32_t driver_restarts; /* drivers the guard started after one died or hung */
    _Atomic uint64_t driver_lost_ns;  /* when the guard last lost the driver */
    _Atomic uint32_t driver_down_ms;  /* how long the last driver outage lasted (guard's view) */
    _Atomic uint32_t driver_detect_us;/* last good reply from the old driver -> declared lost */
    char driver_why[40];              /* why the guard declared the driver lost */
    _Atomic int32_t  plant_pid;
    _Atomic uint32_t hw_gap_max_us;   /* longest time the blower went without a command write,
                                       * seen by the hardware itself (since the last stats reset) */
    _Atomic uint32_t hw_last_gap_us;  /* the last such gap longer than 3 ms */
    _Atomic uint32_t hw_wd_trips;     /* times the 100 ms hardware watchdog stopped the blower */
    _Atomic uint32_t guard_pauses;    /* guard ticks that came > 5 ms late (the guard itself was not run) */
    _Atomic uint32_t guard_pause_max_us;
    _Atomic uint32_t vm_pauses;       /* 1 kHz board ticks that came > 5 ms late: the whole VM was not run */
    _Atomic uint32_t vm_pause_max_us;
    _Atomic uint64_t drv_busy_ns;     /* the driver last started handling a request (any client) */

    /* telemetry */
    _Atomic uint64_t ring_head;       /* index of next frame to write */
    tidal_frame_t ring[TIDAL_RING];
} tidal_shm_t;

/* ---- Messages to ventd ("tidal/vent") and guard ("tidal/guard") ---- */
#define TIDAL_MSG_TYPE 0x7d00       /* above _IO_MAX so it is not mistaken for an io message */
enum {
    MSG_SET_SETTINGS = TIDAL_MSG_TYPE + 1,
    MSG_GET_SETTINGS,
    MSG_ACK_ALARMS,
    MSG_HELLO,                      /* ventd -> guard: I am alive (identity = kernel's sender pid) */
    MSG_SETTINGS,                   /* ventd -> guard: settings I just validated and applied */
    MSG_LAB,                        /* tidal-web -> guard: fault-lab request (subtype = enum below) */
};
enum { HELLO_OFFER = 0,             /* "use my settings" (fresh start, or a new guard) */
       HELLO_RESUME = 1 };          /* "give me yours" (respawned controller) */
enum { LAB_KILL = 1, LAB_HANG, LAB_RESUME, LAB_RT_ON, LAB_RT_OFF,
       LAB_GUARD_ON, LAB_GUARD_OFF, LAB_RESET_STATS, LAB_CRASH_GUARD, LAB_SET_PATIENT,
       LAB_CRASH_DRIVER, LAB_HANG_DRIVER };

/* tidal-web drops root and runs as this uid: it can read the shared state and
 * talk to the guard and the driver, but it cannot write shared memory or
 * signal the controller. */
#define TIDAL_WEB_UID 1001
typedef struct {
    uint16_t type;
    uint16_t subtype;
    int32_t  pid;
    tidal_settings_t settings;
    tidal_patient_t  patient;       /* LAB_SET_PATIENT */
} tidal_msg_t;

typedef struct {
    int32_t status;
    tidal_settings_t settings;
} tidal_reply_t;

#define PULSE_TICK      (_PULSE_CODE_MINAVAIL + 0)   /* periodic timer */
#define PULSE_HEARTBEAT (_PULSE_CODE_MINAVAIL + 1)   /* ventd -> guard each cycle */

/* helpers implemented in common.c */
tidal_shm_t *tidal_shm_map(int create);
tidal_hwregs_t *tidal_hwregs_map(int create);
/* devctl(DCMD_TIDAL_XFER) with a kernel timeout on the send and reply phases
 * (TimerTimeout): a hung driver cannot block the caller. Returns errno. */
int tidal_xfer_timed(int fd, tidal_xfer_t *x, uint64_t timeout_ns);
int tidal_devctl_timed(int fd, int dcmd, void *data, size_t n, uint64_t timeout_ns);
const tidal_shm_t *tidal_shm_map_ro(void);
int  tidal_settings_valid(const tidal_settings_t *s);
uint64_t tidal_now_ns(void);
void tidal_default_settings(tidal_settings_t *s);
int  tidal_set_fifo(int prio);
void tidal_push_frame(tidal_shm_t *s, const tidal_frame_t *f);
int tidal_rogue_probe(const tidal_shm_t *s, int fd, int hb_ms, char *out, size_t n);

uint32_t tidal_policy_type(const char *name);   /* 0 = no security policy */

#endif
