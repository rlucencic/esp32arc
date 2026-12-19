/* times() through RISC OS's monotonic clock (centiseconds) */
struct tms { long tms_utime, tms_stime, tms_cutime, tms_cstime; };
int times();
