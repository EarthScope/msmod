/***************************************************************************
 * clockcorr.c - Functions and structures related to clock correction option ms msmod.
 *
 * Clock correction (--cc) option is described in msmod man page, -h, -H options of msmod program
 * Specs of the option is provided here:
 * https://github.com/FDSN/OBS-standards/blob/main/other/msmod_drift_addition.md
 *
 * Written by Ilya Dricker (2025), ISTI.
 * Ported to libmseed 3 (nanosecond time, miniSEED 2 and 3 records).
 ***************************************************************************/

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/types.h>

#include <libmseed.h>

#include "clockcorr.h"

/* Tolerances, in nanoseconds */
#define CC_BOUNDS_MARGIN ((nstime_t)2 * NSTMODULUS)   /* Data allowed outside instrument time range */
#define CC_POLY_TOLERANCE ((nstime_t)NSTMODULUS / 1000) /* 1 millisecond */

typedef struct {
    size_t n;
    double *x;
    double *a;
    double *b;
    double *c;
    double *d;
} CubicSpline;

static double *parse_doubles(const char *input, int *count_out);
static int process_cc_is_in_bounds(nstime_t msr_nstime, nstime_t msr_duration, ClockCorrConfig *cc_config);
static int process_calc_cc(nstime_t msr_nstime, ClockCorrConfig *cc_config, nstime_t *correction);
static int process_calc_cc_linear(nstime_t msr_nstime, ClockCorrConfig *cc_config, nstime_t *correction);
static int process_calc_cc_spline(nstime_t msr_nstime, ClockCorrConfig *cc_config, nstime_t *correction);
static int process_calc_cc_polynomial(nstime_t msr_nstime, ClockCorrConfig *cc_config, nstime_t *correction);
static int verify_cc_polynomial_config(ClockCorrConfig *cc_config);
static int build_cubic_spline(const double *x, const double *y, size_t n, CubicSpline *spline);
static double evaluate_spline(const CubicSpline *spline, double xval);
static void free_cubic_spline(CubicSpline *spline);

/**
 * @brief Parses a space-separated string of numbers into an array of doubles.
 *
 * This function takes a string containing space-separated numeric values
 * (e.g., "1.2 3.4 5.6"), parses them, and returns a dynamically allocated array
 * of doubles. The number of parsed elements is returned through the `count_out` pointer.
 *
 * @param input      A null-terminated string containing space-separated double values.
 * @param count_out  Pointer to an integer where the number of parsed doubles will be stored.
 *
 * @return A pointer to a newly allocated array of doubles, or NULL on failure
 *         (including when a token is not a number).
 *
 * @note The caller is responsible for freeing the returned array.
 *
 * @author Ilya Dricker, ISTI
 */
static double *parse_doubles(const char *input, int *count_out)
{
    if (!input || !count_out) return NULL;

    *count_out = 0;

    char *copy = strdup(input);
    if (!copy) return NULL;

    // First pass: count tokens
    size_t count = 0;
    char *token = strtok(copy, " \t");
    while (token)
    {
        count++;
        token = strtok(NULL, " \t");
    }
    free(copy);

    if (count == 0)
        return NULL;

    // Allocate array of exact size
    double *array = malloc(count * sizeof(double));
    if (!array) return NULL;

    // Second pass: parse values
    copy = strdup(input);
    if (!copy)
    {
        free(array);
        return NULL;
    }

    size_t i = 0;
    token = strtok(copy, " \t");
    while (token && i < count)
    {
        char *endptr = NULL;
        array[i++] = strtod(token, &endptr);
        if (endptr == token || *endptr != '\0')
        {
            free(copy);
            free(array);
            return NULL;
        }
        token = strtok(NULL, " \t");
    }

    free(copy);
    *count_out = (int)count;
    return array;
}

/**
 * @brief Free a ClockCorrConfig and all associated memory.
 */
void free_cc_config(ClockCorrConfig *cc_config)
{
    if (!cc_config)
        return;

    free(cc_config->inst_time);
    free(cc_config->ref_time);
    free(cc_config->coeff);
    free(cc_config);
}

/**
 * @brief Reads and parses a clock correction configuration file.
 *
 * This function reads a clock correction (CC) configuration file specified by `ccfilename`.
 * It supports multiple correction types (`piecewise_linear`, `cubic_spline`, `polynomial`) and
 * parses timestamp records and (if applicable) polynomial coefficients.
 *
 * The function performs several validations:
 * - Validates format of the file lines.
 * - Requires a type and at least two time lines.
 * - Ensures timestamps are in strictly increasing order.
 * - Verifies polynomial consistency if the polynomial correction type is used.
 *
 * @param ccfilename  Path to the clock correction configuration file.
 *
 * @return Pointer to a dynamically allocated `ClockCorrConfig` structure, or NULL on error.
 *         Free with free_cc_config().
 *
 * @note Lines beginning with '#' are treated as comments and ignored.
 *
 * @author Ilya Dricker, ISTI
 */
ClockCorrConfig *read_cc_config(const char *ccfilename)
{
#define MAX_LINE_LENGTH 256

   FILE *fd;
   ClockCorrConfig *cc_config = NULL;
   nstime_t nstime_inst, nstime_ref;
   char line[MAX_LINE_LENGTH];
   char instTime[MAX_LINE_LENGTH];
   char refTime[MAX_LINE_LENGTH];
   int lineNum = 0;
   int isValid;

   fd = fopen(ccfilename, "r");
   if (!fd)
   {
      ms_log (2, "Cannot open clock correction parameter file %s: %s\n", ccfilename, strerror(errno));
      return NULL;
   }

   cc_config = (ClockCorrConfig *) calloc(1, sizeof(ClockCorrConfig));
   if (!cc_config)
   {
      ms_log (2, "Cannot allocate memory for ClockCorrConfig structure\n");
      fclose(fd);
      return NULL;
   }

   while (fgets(line, sizeof(line), fd) != NULL)
   {
      // Remove newline if present
      line[strcspn(line, "\r\n")] = 0;
      lineNum++;

      // Check if line starts with "#"
      if (line[0] == '#')
      {
         continue;
      }
      // Check if line starts with "type:"
      else if (strncmp(line, "type:", 5) == 0)
      {
         int typeend = 0;

         if (sscanf(line + 5, " %19s%n", cc_config->type, &typeend) != 1)
         {
            ms_log (2, "Missing clock correction type value: line %d\n", lineNum);
            goto error;
         }

         // Check if type is in the allowed list
         isValid = strcasecmp(cc_config->type, "piecewise_linear") == 0 ||
                   strcasecmp(cc_config->type, "cubic_spline") == 0 ||
                   strcasecmp(cc_config->type, "polynomial") == 0;

         if (!isValid)
         {
            ms_log (2, "Unknown clock correction type '%s': line %d\n", cc_config->type, lineNum);
            goto error;
         }

         if (strcasecmp(cc_config->type, "polynomial") == 0)
         {
            /* Fill polynomial coeffs, following the type value */
            free(cc_config->coeff);
            cc_config->coeff = parse_doubles(line + 5 + typeend, &(cc_config->num_coeffs));
            if (!cc_config->coeff)
            {
               ms_log (2, "Improperly formatted polynomial coefficients: line %d\n", lineNum);
               goto error;
            }
         }
      }
      // Check if line starts with a digit: it is interpreted as time
      else if (isdigit((unsigned char)line[0]))
      {
         nstime_t *newinst, *newref;

         if (sscanf(line, "%255s %255s", instTime, refTime) != 2)
         {
            ms_log (2, "Expected instrument and reference times: line %d\n", lineNum);
            goto error;
         }
         if (NSTERROR == (nstime_inst = ms_timestr2nstime(instTime)))
         {
            ms_log (2, "Cannot convert instrument time '%s': line %d\n", instTime, lineNum);
            goto error;
         }
         if (NSTERROR == (nstime_ref = ms_timestr2nstime(refTime)))
         {
            ms_log (2, "Cannot convert reference time '%s': line %d\n", refTime, lineNum);
            goto error;
         }

         newinst = (nstime_t *) realloc(cc_config->inst_time, (cc_config->num_records + 1) * sizeof(nstime_t));
         if (newinst)
            cc_config->inst_time = newinst;
         newref = (nstime_t *) realloc(cc_config->ref_time, (cc_config->num_records + 1) * sizeof(nstime_t));
         if (newref)
            cc_config->ref_time = newref;
         if (!newinst || !newref)
         {
            ms_log (2, "Cannot allocate memory for time arrays\n");
            goto error;
         }

         cc_config->inst_time[cc_config->num_records] = nstime_inst;
         cc_config->ref_time[cc_config->num_records] = nstime_ref;
         cc_config->num_records++;
      }
   }

   fclose(fd);
   fd = NULL;

   if (cc_config->type[0] == '\0')
   {
      ms_log (2, "No 'type:' line found in %s\n", ccfilename);
      goto error;
   }

   if (cc_config->num_records < 2)
   {
      ms_log (2, "At least 2 time lines are required in %s, found %d\n", ccfilename, cc_config->num_records);
      goto error;
   }

   //Verify that each time column is monotonically increasing
   for (int i = 0; i < (cc_config->num_records - 1); i++)
   {
      if (cc_config->inst_time[i+1] <= cc_config->inst_time[i])
      {
         ms_log (2, "Non-increasing instrument times: time line {#%d}\n", i + 1);
         goto error;
      }
      if (cc_config->ref_time[i+1] <= cc_config->ref_time[i])
      {
         ms_log (2, "Non-increasing reference times: time line {#%d}\n", i + 1);
         goto error;
      }
   }

   // If polynomial correction, verify that it
   //   produces the indicated    "reference_times" when applied
   //   to the corresponding "instrument_times" (note, the equation
   // is the inverse of that written in the help)
   if (verify_cc_polynomial_config(cc_config))
   {
      // Errors -if any - are printed inside the function
      goto error;
   }

   return cc_config;

error:
   if (fd)
      fclose(fd);
   free_cc_config(cc_config);
   return NULL;
}

/**
 * @brief Applies clock correction to a miniSEED record based on the given correction configuration.
 *
 * The record start time is adjusted using a correction value determined from
 * `cc_config`, and the correction is stored as the record's time correction
 * (the /FDSN/Time/Correction extra header).  When packed as miniSEED 2, libmseed
 * writes this to the fixed header time correction field and sets the "time
 * correction applied" activity flag bit.  Any existing time correction value
 * is replaced.
 *
 * @param cc_config Clock correction configuration used to compute correction.
 * @param msr       The record whose timing will be corrected.
 * @param recnum    Record number used for logging.
 *
 * @return 0 on success; non-zero on failure (e.g., bounds error, time conversion error).
 *
 * @note Correction details are logged to stderr, with a header on the first call.
 *
 * @author Ilya Dricker, ISTI
 */
int process_cc(ClockCorrConfig *cc_config, MS3Record *msr, int64_t recnum)
{
   int retVal = 0;
   nstime_t msr_nstime;
   nstime_t msr_duration;
   nstime_t correction;
   double correction_sec;
   static int print_log_header = 1;
   char orig_time_str[40];
   char corr_time_str[40];

   if (!cc_config || !msr)
      return -1;

   msr_nstime = msr->starttime;
   msr_duration = msr3_endtime(msr) - msr->starttime;

   // Verify that data times are included in the "Instrument bounds"
   retVal = process_cc_is_in_bounds(msr_nstime, msr_duration, cc_config);
   if (retVal)
   {
      return retVal;
   }

   // Calculate the time correction needed, by the selected method
   retVal = process_calc_cc(msr_nstime, cc_config, &correction);
   if (retVal)
   {
      return retVal;
   }

   // Apply this to the record start time
   msr->starttime = msr_nstime + correction;

   // Put this value in the time correction header, in seconds
   correction_sec = (double)correction / NSTMODULUS;
   if (mseh_set_number(msr, "/FDSN/Time/Correction", &correction_sec))
   {
      ms_log (2, "%s: Cannot set time correction extra header\n", msr->sid);
      return -1;
   }

   // Log activity
   if (print_log_header)
   {
      ms_log (1, "# RecNo  Instrument time               Corrected to reference        Corrected-Instrument  Instrument-sync_inst[0]\n");
      print_log_header = 0;
   }

   if (!ms_nstime2timestr_n(msr_nstime, orig_time_str, sizeof(orig_time_str), ISOMONTHDAY_Z, NANO_MICRO_NONE) ||
       !ms_nstime2timestr_n(msr_nstime + correction, corr_time_str, sizeof(corr_time_str), ISOMONTHDAY_Z, NANO_MICRO_NONE))
   {
      ms_log (2, "ms_nstime2timestr_n() failed\n");
      return -1;
   }

   ms_log (1, "%7" PRId64 "  %-28s  %-28s  %20.6f  %23.6f\n",
           recnum,
           orig_time_str,
           corr_time_str,
           correction_sec,
           (double)(msr_nstime - cc_config->inst_time[0]) / NSTMODULUS);

   return 0;
}

/**
 * @brief Checks if the record time span falls within valid instrument time bounds.
 *
 * A 2-second margin is permitted at each end to accommodate minor misalignments:
 * - If the data starts more than 2 seconds before the first configured instrument time,
 *   the function reports an error.
 * - If the data ends more than 2 seconds after the last configured instrument time,
 *   the function also reports an error.
 *
 * @return 0 if within acceptable bounds; -1 otherwise.
 *
 * @author Ilya Dricker, ISTI
 */
static int process_cc_is_in_bounds(nstime_t msr_nstime, nstime_t msr_duration, ClockCorrConfig *cc_config)
{
   nstime_t first = cc_config->inst_time[0];
   nstime_t last = cc_config->inst_time[cc_config->num_records - 1];

   if (msr_nstime + CC_BOUNDS_MARGIN < first)
   {
      ms_log (2, "Data starts before first instrument time (by %.2f seconds)\n",
              (double)(first - msr_nstime) / NSTMODULUS);
      return -1;
   }

   if (msr_nstime + msr_duration - CC_BOUNDS_MARGIN > last)
   {
      ms_log (2, "Data ends after last instrument time (by %.2f seconds)\n",
              (double)(msr_nstime + msr_duration - last) / NSTMODULUS);
      return -1;
   }

   return 0;
}

/**
 * @brief Calculates the clock correction for a given time using the specified correction method.
 *
 * Supported correction types:
 * - `"piecewise_linear"`: Uses linear interpolation between time pairs.
 * - `"cubic_spline"`: Uses cubic spline interpolation.
 * - `"polynomial"`: Evaluates a fitted polynomial over instrument time.
 *
 * @param msr_nstime   The time (nanoseconds) of the record.
 * @param cc_config    Pointer to the clock correction configuration structure.
 * @param correction   Output pointer to store the calculated time correction (nanoseconds).
 *
 * @return 0 on success; -1 if the correction type is invalid or on internal errors.
 *
 * @author Ilya Dricker, ISTI
 */
static int process_calc_cc(nstime_t msr_nstime, ClockCorrConfig *cc_config, nstime_t *correction)
{
   if (!cc_config)
      return -1;
   if (0 == strcasecmp(cc_config->type, "piecewise_linear"))
      return (process_calc_cc_linear(msr_nstime, cc_config, correction));
   else if (0 == strcasecmp(cc_config->type, "cubic_spline"))
      return (process_calc_cc_spline(msr_nstime, cc_config, correction));
   else if (0 == strcasecmp(cc_config->type, "polynomial"))
      return (process_calc_cc_polynomial(msr_nstime, cc_config, correction));

   ms_log (2, "Clock correction type '%s' is not valid\n", cc_config->type);
   return -1;
}

/**
 * Perform piecewise linear time correction.
 *
 * @param msr_nstime The time to correct.
 * @param cc_config  Instrument and reference times.
 * @param correction Returned time correction (nanoseconds).
 * @retVal 0 in case of success; -1 in case of failure
 *
 * @author Ilya Dricker, ISTI
 */
static int process_calc_cc_linear(nstime_t msr_nstime, ClockCorrConfig *cc_config, nstime_t *correction)
{
    if (cc_config->num_records < 2)
    {
        ms_log (2, "Need at least 2 points in linear time correction\n");
        return -1;
    }

    for (int n = 0; n < cc_config->num_records - 1; n++)
    {
        nstime_t t0 = cc_config->inst_time[n];
        nstime_t t1 = cc_config->inst_time[n+1];

        if (msr_nstime >= t0 && msr_nstime <= t1)
        {
            double dT = (double)(msr_nstime - t0);
            double inst_delta = (double)(t1 - t0);
            double ref_delta = (double)(cc_config->ref_time[n+1] - cc_config->ref_time[n]);
            double coeff_a = (double)(cc_config->ref_time[n] - t0);

            *correction = (nstime_t)llround(dT * (ref_delta / inst_delta) - dT + coeff_a);

            return 0;
        }
    }

    // If we reach here, msr_nstime is outside the known intervals
    ms_log (2, "Record start time is out of interpolation bounds\n");
    return -1;
}

/**
 * @brief Computes clock correction using cubic spline interpolation.
 *
 * The difference between reference and instrument times (in seconds) is modeled
 * as a natural cubic spline over instrument time. The spline is evaluated at the
 * target time to determine the correction to apply.
 *
 * @param msr_nstime   Instrument time (nanoseconds) for which correction is computed.
 * @param cc_config    Clock correction configuration containing input time pairs.
 * @param correction   Output pointer for the calculated time correction (nanoseconds).
 *
 * @return 0 on success; -1 on error.
 *
 * @author Ilya Dricker, ISTI
 */
static int process_calc_cc_spline(nstime_t msr_nstime, ClockCorrConfig *cc_config, nstime_t *correction)
{
   if (!cc_config || !cc_config->inst_time || !cc_config->ref_time || cc_config->num_records < 2)
   {
      ms_log (2, "Invalid ClockCorrConfig for spline correction\n");
      return -1;
   }

   size_t n = (size_t)cc_config->num_records;
   double *x = malloc(n * sizeof(double));
   double *y = malloc(n * sizeof(double));
   if (!x || !y)
   {
      ms_log (2, "Memory allocation failed\n");
      free(x); free(y);
      return -1;
   }

   nstime_t t0 = cc_config->inst_time[0];

   for (size_t i = 0; i < n; i++)
   {
      x[i] = (double)(cc_config->inst_time[i] - t0) / NSTMODULUS;  // seconds
      y[i] = (double)(cc_config->ref_time[i] - cc_config->inst_time[i]) / NSTMODULUS;  // ref - inst
   }

   double dT = (double)(msr_nstime - t0) / NSTMODULUS;

   CubicSpline spline;
   if (build_cubic_spline(x, y, n, &spline) != 0)
   {
      ms_log (2, "Spline construction failed\n");
      free(x); free(y);
      return -1;
   }

   double delta_sec = evaluate_spline(&spline, dT);
   *correction = (nstime_t)llround(delta_sec * NSTMODULUS);

   free(x); free(y);
   free_cubic_spline(&spline);

   return 0;
}

/**
 * @brief Perform polynomial time correction.
 *
 * The correction model evaluated is:
 *
 *     correction = -(a0 + a1*dT + a2*dT^2 + ...)
 *
 * where:
 *   - dT = instrument_time - instrument_time[0], in seconds
 *   - a0, a1, ..., an are the polynomial coefficients provided in the configuration
 *
 * @param msr_nstime   The instrument time to correct (nanoseconds).
 * @param cc_config    ClockCorrConfig containing coefficients and instrument_time[0].
 * @param correction   Output pointer receiving the computed correction (nanoseconds).
 *
 * @return 0 on success, -1 on failure.
 */
static int process_calc_cc_polynomial(nstime_t msr_nstime, ClockCorrConfig *cc_config, nstime_t *correction)
{
   if (!cc_config || !cc_config->coeff || cc_config->num_coeffs < 1)
   {
      ms_log (2, "Invalid polynomial configuration\n");
      return -1;
   }

   if (!cc_config->inst_time || cc_config->num_records < 1)
   {
      ms_log (2, "instrument_time[0] required to calculate dT\n");
      return -1;
   }

   double dT = (double)(msr_nstime - cc_config->inst_time[0]) / NSTMODULUS;

   double poly_correction = 0.0;

   for (int i = 0; i < cc_config->num_coeffs; i++)
   {
      poly_correction += cc_config->coeff[i] * pow(dT, i);
   }

   *correction = (nstime_t)llround(-1 * poly_correction * NSTMODULUS);
   return 0;
}

/**
 * @brief Verifies that the polynomial clock correction configuration reproduces reference times.
 *
 * Applies the polynomial correction to each instrument time in the configuration and
 * compares the result with the corresponding reference time. If the difference exceeds
 * 1 millisecond, an error is reported.
 *
 * If the configuration is not of type `"polynomial"`, the function returns success (0).
 *
 * @return 0 if all corrected times match reference times within the threshold; -1 otherwise.
 *
 * @author Ilya Dricker, ISTI
 */
static int verify_cc_polynomial_config(ClockCorrConfig *cc_config)
{
   nstime_t correction;
   char orig_time_str[40];
   char corr_time_str[40];
   char ref_time_str[40];

   // If it is not polynomial stop testing, return Success
   if (0 != strcasecmp(cc_config->type, "polynomial"))
      return 0;

   for (int i = 0; i < cc_config->num_records; i++)
   {
      if (process_calc_cc_polynomial(cc_config->inst_time[i], cc_config, &correction))
      {
         ms_log (2, "Polynomial does not generate reference corrected times\n");
         return -1;
      }

      // Check results
      if (llabs(cc_config->ref_time[i] - correction - cc_config->inst_time[i]) > CC_POLY_TOLERANCE)
      {
         if (!ms_nstime2timestr_n(cc_config->inst_time[i], orig_time_str, sizeof(orig_time_str), ISOMONTHDAY_Z, NANO_MICRO_NONE) ||
             !ms_nstime2timestr_n(cc_config->inst_time[i] + correction, corr_time_str, sizeof(corr_time_str), ISOMONTHDAY_Z, NANO_MICRO_NONE) ||
             !ms_nstime2timestr_n(cc_config->ref_time[i], ref_time_str, sizeof(ref_time_str), ISOMONTHDAY_Z, NANO_MICRO_NONE))
         {
            ms_log (2, "ms_nstime2timestr_n() failed\n");
            return -1;
         }

         ms_log (2, "Polynomial does not generate reference corrected times\n");
         ms_log (1, "INSTRUMENT_TIME              |   REFERENCE_TIME             |    CORRECTED_TIME            | CORRECTED-REFERENCE (s)\n");
         ms_log (1, "---------------------------- | ---------------------------- | ---------------------------- | -----------------------\n");
         ms_log (1, "%-28s | %-28s | %-28s | %10.6f\n",
                 orig_time_str,
                 ref_time_str,
                 corr_time_str,
                 (double)(cc_config->inst_time[i] + correction - cc_config->ref_time[i]) / NSTMODULUS);

         return -1;
      }
   }

   return 0;
}

/**
 * @brief Free the arrays of a CubicSpline.
 */
static void free_cubic_spline(CubicSpline *spline)
{
    free(spline->x); free(spline->a); free(spline->b); free(spline->c); free(spline->d);
    spline->x = spline->a = spline->b = spline->c = spline->d = NULL;
}

/**
 * @brief Constructs a natural cubic spline interpolation from given data points.
 *
 * Computes the coefficients of a cubic spline that interpolates the data points
 * `(x[i], y[i])` for `i = 0 ... n-1` using the standard tridiagonal solver for
 * second derivatives.
 *
 * @param x       Array of x-coordinates (must be strictly increasing), length n.
 * @param y       Array of y-coordinates, length n.
 * @param n       Number of data points (>= 2).
 * @param spline  Pointer to a `CubicSpline` struct where the spline data will be stored.
 *
 * @return 0 on success; -1 if memory allocation fails.
 *
 * @note The caller is responsible for freeing the spline with free_cubic_spline() on success.
 */
static int build_cubic_spline(const double *x, const double *y, size_t n, CubicSpline *spline)
{
    int retval = -1;
    double *h = NULL, *alpha = NULL, *l = NULL, *mu = NULL, *z = NULL;

    spline->n = n;
    spline->x = malloc(n * sizeof(double));
    spline->a = malloc(n * sizeof(double));
    spline->b = malloc((n - 1) * sizeof(double));
    spline->c = malloc(n * sizeof(double));
    spline->d = malloc((n - 1) * sizeof(double));
    if (!spline->x || !spline->a || !spline->b || !spline->c || !spline->d)
        goto cleanup;

    for (size_t i = 0; i < n; i++)
    {
        spline->x[i] = x[i];
        spline->a[i] = y[i];
    }

    h = malloc((n - 1) * sizeof(double));
    alpha = malloc((n - 1) * sizeof(double));
    l = malloc(n * sizeof(double));
    mu = malloc(n * sizeof(double));
    z = malloc(n * sizeof(double));
    if (!h || !alpha || !l || !mu || !z)
        goto cleanup;

    for (size_t i = 0; i < n - 1; i++)
        h[i] = x[i+1] - x[i];

    for (size_t i = 1; i < n - 1; i++)
        alpha[i] = (3.0 / h[i]) * (y[i+1] - y[i]) - (3.0 / h[i-1]) * (y[i] - y[i-1]);

    l[0] = 1.0; mu[0] = 0.0; z[0] = 0.0;
    for (size_t i = 1; i < n - 1; i++)
    {
        l[i] = 2.0 * (x[i+1] - x[i-1]) - h[i-1] * mu[i-1];
        mu[i] = h[i] / l[i];
        z[i] = (alpha[i] - h[i-1] * z[i-1]) / l[i];
    }

    l[n-1] = 1.0; z[n-1] = 0.0; spline->c[n-1] = 0.0;
    for (ssize_t j = (ssize_t)n - 2; j >= 0; j--)
    {
        spline->c[j] = z[j] - mu[j] * spline->c[j+1];
        spline->b[j] = (spline->a[j+1] - spline->a[j]) / h[j]
                       - h[j] * (spline->c[j+1] + 2.0 * spline->c[j]) / 3.0;
        spline->d[j] = (spline->c[j+1] - spline->c[j]) / (3.0 * h[j]);
    }

    retval = 0;

cleanup:
    free(h); free(alpha); free(l); free(mu); free(z);
    if (retval)
        free_cubic_spline(spline);
    return retval;
}

/**
 * @brief Evaluates the cubic spline at a given x-value.
 *
 * @note If `xval` is outside the spline's range, the last interval is used for extrapolation.
 */
static double evaluate_spline(const CubicSpline *spline, double xval)
{
    size_t i = spline->n - 2;
    for (size_t j = 0; j < spline->n - 1; j++)
    {
        if (xval >= spline->x[j] && xval <= spline->x[j+1])
        {
            i = j;
            break;
        }
    }
    double dx = xval - spline->x[i];
    return spline->a[i] + spline->b[i]*dx + spline->c[i]*dx*dx + spline->d[i]*dx*dx*dx;
}
