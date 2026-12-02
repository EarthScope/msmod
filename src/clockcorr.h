#ifndef CLOCKCORR_H
#define CLOCKCORR_H

#include <stdint.h>

#include <libmseed.h>

typedef struct ClockCorrConfig_s {
  char type[20];
  nstime_t *inst_time;
  nstime_t *ref_time;
  int num_records;
  double *coeff;
  int num_coeffs;
} ClockCorrConfig;

extern int process_cc (ClockCorrConfig *cc_config, MS3Record *msr, int64_t recnum);
extern ClockCorrConfig *read_cc_config (const char *ccfilename);
extern void free_cc_config (ClockCorrConfig *cc_config);

#endif /* CLOCKCORR_H */
