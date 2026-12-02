/***************************************************************************
 * msmod.c - miniSEED modifier.
 *
 * Opens user specified file(s), parses records, makes requested
 * modifications and writes the data back out.
 *
 * Copyright 2025 EarthScope Data Services
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 ***************************************************************************/

/* Note to future hackers:
 *
 * The current framework does not allow easily adding the modification
 * of key fields like byte-order and record length because modifying
 * these fields triggers libmseed to make changes during packing.
 * This is in part due to the assumption in libmseed that records read
 * are valid and not fundamentally broken.  For instance an option to
 * change the byte-order flag would imply that the original byte-order
 * is not correct or, in the case of libmseed, that the user is
 * requesting a change. A modification engine that does not require
 * the use of libmseed's ms_packheader() would be able to make any
 * arbitrary change, but said engine would additionally need to deal
 * with all the byte order and parsing issues.
 */

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <regex.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <libmseed.h>

#include "clockcorr.h"

#define VERSION "2.0DEV"
#define PACKAGE "msmod"

/* Return value from processmods() for a clock correction failure */
#define CCERROR -100

/* For a linked list of input files */
typedef struct Filelink_s
{
  char *filename;
  struct Filelink_s *next;
} Filelink;

static int processmods (MS3Record *msr, int64_t recnum);
static int processparam (int argcount, char **argvec);
static char *getoptval (int argcount, char **argvec, int argopt);
static void addfile (char *filename);
static int lisnumber (char *number);
static int readregexfile (char *regexfile, char **pppattern);
static void freefilelist (void);
static void usage (void);

static flag verbose           = 0;
static flag basicsum          = 0;        /* Controls printing of basic summary */
static nstime_t starttime     = NSTUNSET; /* Limit to records after starttime */
static nstime_t endtime       = NSTUNSET; /* Limit to records before endtime */
static nstime_t starttimecont = NSTUNSET; /* Limit to records that contain or start after starttime */
static nstime_t endtimecont   = NSTUNSET; /* Limit to records that contain or end before endtime */
static regex_t *match         = NULL;     /* Compiled match regex */
static regex_t *reject        = NULL;     /* Compiled reject regex */
static char *outputfile       = NULL;     /* Single output file */
static flag overwriteinput    = 0;        /* Overwrite input records after modifying */
static Filelink *filelist     = NULL;

/* Modification specifiers */
static char *modnet         = NULL;
static char *modsta         = NULL;
static char *modloc         = NULL;
static char *modchan        = NULL;
static char modquality      = 0;
static double modtimeshift  = 0;
static double modtimecorr   = 0;
static double modsamprate   = 0;
static int modencoding      = -1;
static int modtimingquality = -1;
static ClockCorrConfig *cc_config = NULL; /* Clock correction configuration */

int
main (int argc, char **argv)
{
  Filelink *flp      = NULL;
  MS3Record *msr     = NULL;
  MS3FileParam *msfp = NULL;

  int retcode    = MS_NOERROR;
  uint32_t flags = 0;
  FILE *ofp      = NULL;
  flag stopflag  = 0;
  off_t filepos  = 0;

  long long int totalfiles = 0;
  long long int totalrecs  = 0;

  char timestring[64];

  char recordbuffer[8192];
  int recordlength;

  int writefd = 0;
  int64_t filerecs = 0; /* Record count in current file, for logging */
  flag ccerror   = 0;

  /* Set default error message prefix */
  ms_loginit (NULL, NULL, NULL, "ERROR: ");

  /* Process input parameters */
  if (processparam (argc, argv) < 0)
    return -1;

  /* Read leap second list file if env. var. LIBMSEED_LEAPSECOND_FILE is set */
  ms_readleapseconds ("LIBMSEED_LEAPSECOND_FILE");

  /* Open the output file if specified */
  if (outputfile)
  {
    if (strcmp (outputfile, "-") == 0)
    {
      ofp = stdout;
    }
    else if ((ofp = fopen (outputfile, "wb")) == NULL)
    {
      fprintf (stderr, "Cannot open output file: %s (%s)\n",
               outputfile, strerror (errno));
      return -1;
    }
  }

  flp = filelist;

  while (flp != 0 && !stopflag)
  {
    if (verbose >= 2)
      fprintf (stderr, "Processing: %s\n", flp->filename);

    /* Open input file for writing if overwriting and not using stdin */
    if (overwriteinput && strcmp (flp->filename, "_"))
    {
      if ((writefd = open (flp->filename, O_WRONLY, 0)) == -1)
      {
        fprintf (stderr, "Error opening %s for overwriting: %s\n",
                 flp->filename, strerror (errno));
        flp = flp->next;
      }
    }

    filerecs = 0;

    /* Loop over the input file */
    for (;;)
    {
      if ((retcode = ms3_readmsr_r (&msfp, &msr, flp->filename, flags, verbose)) != MS_NOERROR)
        break;

      /* Check if record matches start/end time criteria */
      if (starttime != NSTUNSET && (msr->starttime < starttime))
      {
        if (verbose >= 3)
        {
          ms_nstime2timestr (msr->starttime, timestring, ISOMONTHDAY_Z, NANO);
          fprintf (stderr, "Skipping (starttime) %s, %s\n", msr->sid, timestring);
        }
        continue;
      }

      if (endtime != NSTUNSET && (msr3_endtime (msr) > endtime))
      {
        if (verbose >= 3)
        {
          ms_nstime2timestr (msr->starttime, timestring, ISOMONTHDAY_Z, NANO);
          fprintf (stderr, "Skipping (endtime) %s, %s\n", msr->sid, timestring);
        }
        continue;
      }

      /* Check if record matches start/end time criteria */
      if (starttimecont != NSTUNSET || endtimecont != NSTUNSET)
      {
        nstime_t recendtime = msr3_endtime (msr);

        if (starttimecont != NSTUNSET && (msr->starttime < starttimecont && !(msr->starttime <= starttimecont && recendtime >= starttimecont)))
        {
          if (verbose >= 3)
          {
            ms_nstime2timestr (msr->starttime, timestring, ISOMONTHDAY_Z, NANO);
            ms_log (1, "Skipping (starttime contains) %s, %s\n", msr->sid, timestring);
          }
          continue;
        }

        if (endtimecont != NSTUNSET && (recendtime > endtimecont && !(msr->starttime <= endtimecont && recendtime >= endtimecont)))
        {
          if (verbose >= 3)
          {
            ms_nstime2timestr (msr->starttime, timestring, ISOMONTHDAY_Z, NANO);
            ms_log (1, "Skipping (endtime contains) %s, %s\n", msr->sid, timestring);
          }
          continue;
        }
      }

      if (match || reject)
      {
        /* Check if record is matched by the match regex */
        if (match)
        {
          if (regexec (match, msr->sid, 0, 0, 0) != 0)
          {
            if (verbose >= 3)
            {
              ms_nstime2timestr (msr->starttime, timestring, ISOMONTHDAY_Z, NANO);
              fprintf (stderr, "Skipping (match) %s, %s\n", msr->sid, timestring);
            }
            continue;
          }
        }

        /* Check if record is rejected by the reject regex */
        if (reject)
        {
          if (regexec (reject, msr->sid, 0, 0, 0) == 0)
          {
            if (verbose >= 3)
            {
              ms_nstime2timestr (msr->starttime, timestring, ISOMONTHDAY_Z, NANO);
              fprintf (stderr, "Skipping (reject) %s, %s\n", msr->sid, timestring);
            }
            continue;
          }
        }
      }

      if (verbose)
      {
        msr3_print (msr, verbose - 1);
      }

      filerecs++;

      /* Perform modifications to record header */
      if ((retcode = processmods (msr, filerecs)) != 0)
      {
        if (retcode == CCERROR)
        {
          fprintf (stderr, "Error processing %s: clock correction failed\n", flp->filename);
          ccerror = 1;
        }

        fprintf (stderr, "ERROR modifying:\n  ");
        msr3_print (msr, verbose - 1);
        stopflag = 1;
        break;
      }

      /* Repack record */
      if (msr->formatversion == 3)
      {
        recordlength = msr3_pack_header3 (msr, recordbuffer, sizeof (recordbuffer), verbose - 1);
      }
      else if (msr->formatversion == 2)
      {
        recordlength = msr3_pack_header2 (msr, recordbuffer, sizeof (recordbuffer), verbose - 1);
      }
      else
      {
        fprintf (stderr, "ERROR, unsupported format version: %d\n", msr->formatversion);
        stopflag = 1;
        break;
      }

      /* Replace input record if specified */
      if (overwriteinput && writefd)
      {
        if (pwrite (writefd, recordbuffer, msr->reclen, filepos) != msr->reclen)
        {
          fprintf (stderr, "ERROR overwriting record in %s: %s\n",
                   flp->filename, strerror (errno));
          break;
        }
      }

      /* Write to a single output file if specified */
      if (ofp)
      {
        if (fwrite (recordbuffer, recordlength, 1, ofp) != 1)
        {
          fprintf (stderr, "ERROR writing to '%s'\n", outputfile);
          stopflag = 1;
          break;
        }
      }

      /* Update record count */
      totalrecs++;
    } /* End of reading records from file */

    /* Print error if not EOF and not a modification error */
    if (retcode != MS_ENDOFFILE && !stopflag)
      fprintf (stderr, "Error reading %s: %s\n",
               flp->filename, ms_errorstr (retcode));

    /* Close input file for overwriting */
    if (writefd)
    {
      close (writefd);
      writefd = 0;
    }

    /* Make sure everything is cleaned up */
    ms3_readmsr_r (&msfp, &msr, NULL, 0, 0);

    totalfiles++;
    flp = flp->next;
  } /* End of looping over file list */

  if (outputfile)
    fclose (ofp);

  /* Remove partial output on clock correction failure */
  if (ccerror)
  {
    if (outputfile && strcmp (outputfile, "-") != 0)
    {
      if (unlink (outputfile) == 0)
        fprintf (stderr, "Removed incomplete output file: %s\n", outputfile);
      else
        fprintf (stderr, "Cannot remove incomplete output file %s: %s\n",
                 outputfile, strerror (errno));
    }

    if (overwriteinput)
      fprintf (stderr, "WARNING: input file(s) may have been partially modified in-place\n");
  }

  if (basicsum)
    printf ("Files: %lld, Records: %lld\n", totalfiles, totalrecs);

  freefilelist ();
  free_cc_config (cc_config);

  if (ccerror)
    return 1;

  return 0;
} /* End of main() */

/***************************************************************************
 * processmods():
 *
 * Process all specified modifcations on the specified MSRecord.  No
 * field validation is done in this routine, all values are expected
 * to be valid for each given field.
 *
 * Returns 0 on success, CCERROR on clock correction failure and -1 on
 * other failures
 ***************************************************************************/
static int
processmods (MS3Record *msr, int64_t recnum)
{
  int ret;

  if (!msr)
    return -1;

  if (modnet || modsta || modloc || modchan)
  {
    char net[10]  = {0};
    char sta[10]  = {0};
    char loc[10]  = {0};
    char chan[10] = {0};

    ret = ms_sid2nslc_n (msr->sid,
                         net, sizeof (net), sta, sizeof (sta),
                         loc, sizeof (loc), chan, sizeof (chan));

    if (ret != 0)
    {
      ms_log (1, "ERROR converting SourceID to NSLC: %s\n", msr->sid);
      return -1;
    }

    /* Copy replacement values to target variables */
    if (modnet)
    {
      strncpy (net, modnet, sizeof (net) - 1);
    }
    if (modsta)
    {
      strncpy (sta, modsta, sizeof (sta) - 1);
    }
    if (modloc)
    {
      strncpy (loc, modloc, sizeof (loc) - 1);
    }
    if (modchan)
    {
      /* If new channel contains a ".", replace with positional value in original */
      if (strchr (modchan, '.'))
      {
        if (strlen (modchan) != strlen (chan))
        {
          ms_log (1, "ERROR, new channel contains '.' for replacement but lengths do not match\n");
          ms_log (1, "ERROR,   New channel: '%s', Original channel: '%s'\n", modchan, chan);
          return -1;
        }
        else
        {
          /* Replace non-dot characters with new channel */
          for (size_t i = 0; i < strlen (modchan); i++)
          {
            if (modchan[i] != '.')
            {
              chan[i] = modchan[i];
            }
          }
        }
      }
      /* Otherwise, use the new channel verbatim */
      else
      {
        strncpy (chan, modchan, sizeof (chan) - 1);
      }
    }

    /* Convert NSLC back to SourceID */
    ret = ms_nslc2sid (msr->sid, sizeof (msr->sid), 0,
                       net, sta, loc, chan);

    if (ret != 0)
    {
      ms_log (1, "ERROR converting NSLC to SourceID, net: '%s', sta: '%s', loc: '%s', chan: '%s'\n",
              net, sta, loc, chan);
      return -1;
    }
  }

  /* Modify data header indicator/quality code */
  // TODO, handle both quality indicators and publication versions
  // if (modquality)
  // {
  //   msr->dataquality = modquality;
  // }

  /* Modify time tag */
  if (modtimeshift)
  {
    if (verbose > 1)
      fprintf (stderr, "Shifting record start time by %g seconds\n", modtimeshift);

    /* Apply time shift to starttime */
    msr->starttime += (nstime_t)(modtimeshift * NSTMODULUS);
  }

  /* Modify time correction value and apply to the time tag */
  if (modtimecorr)
  {
    if (verbose > 1)
      fprintf (stderr, "Applying time correction of %g seconds\n", modtimeshift);

    if (verbose && mseh_exists (msr, "/FDSN/Time/Correction"))
      fprintf (stderr, "Warning, setting time correction replaces an existing correction value\n");

    /* Set the time correction extra header */
    ret = mseh_set_number (msr, "/FDSN/Time/Correction", &modtimecorr);

    /* Apply time shift to starttime */
    msr->starttime += (nstime_t)(modtimecorr * NSTMODULUS);
  }

  /* Modify sampling rate */
  if (modsamprate)
  {
    msr->samprate = modsamprate;
  }

  /* Modify encoding format value */
  if (modencoding != -1)
  {
    msr->encoding = modencoding;
  }

  /* Modify timing quality value value */
  if (modtimingquality != -1)
  {
    mseh_set_number (msr, "/FDSN/Timing/Quality", &modtimingquality);
  }

  /* Apply clock correction if requested, replaces any time correction */
  if (cc_config)
  {
    if (process_cc (cc_config, msr, recnum))
    {
      ms_log (2, "Clock correction processing failed\n");
      return CCERROR;
    }
  }

  return 0;
} /* End of processmods() */

/***************************************************************************
 * processparam():
 * Process the command line parameters.
 *
 * Returns 0 on success, and -1 on failure
 ***************************************************************************/
static int
processparam (int argcount, char **argvec)
{
  int optind;
  char *matchpattern  = NULL;
  char *rejectpattern = NULL;
  char *ccfilename    = NULL;
  char *tptr;

  /* Process all command line arguments */
  for (optind = 1; optind < argcount; optind++)
  {
    if (strcmp (argvec[optind], "-V") == 0)
    {
      fprintf (stderr, "%s version: %s\n", PACKAGE, VERSION);
      exit (0);
    }
    else if (strcmp (argvec[optind], "-h") == 0)
    {
      usage ();
      exit (0);
    }
    else if (strcmp (argvec[optind], "-H") == 0)
    {
      usage ();
      exit (0);
    }
    else if (strncmp (argvec[optind], "-v", 2) == 0)
    {
      verbose += strspn (&argvec[optind][1], "v");
    }
    else if (strcmp (argvec[optind], "-s") == 0)
    {
      basicsum = 1;
    }
    else if (strcmp (argvec[optind], "-ts") == 0)
    {
      starttime = ms_timestr2nstime (getoptval (argcount, argvec, optind++));
      if (starttime == NSTERROR)
        return -1;
    }
    else if (strcmp (argvec[optind], "-te") == 0)
    {
      endtime = ms_timestr2nstime (getoptval (argcount, argvec, optind++));
      if (endtime == NSTERROR)
        return -1;
    }
    else if (strcmp (argvec[optind], "-tsc") == 0)
    {
      starttimecont = ms_timestr2nstime (getoptval (argcount, argvec, optind++));
      if (starttimecont == NSTERROR)
        return -1;
    }
    else if (strcmp (argvec[optind], "-tec") == 0)
    {
      endtimecont = ms_timestr2nstime (getoptval (argcount, argvec, optind++));
      if (endtimecont == NSTERROR)
        return -1;
    }
    else if (strcmp (argvec[optind], "-M") == 0)
    {
      matchpattern = getoptval (argcount, argvec, optind++);
    }
    else if (strcmp (argvec[optind], "-R") == 0)
    {
      rejectpattern = getoptval (argcount, argvec, optind++);
    }
    else if (strcmp (argvec[optind], "-i") == 0)
    {
      overwriteinput = 1;
    }
    else if (strcmp (argvec[optind], "-o") == 0)
    {
      outputfile = getoptval (argcount, argvec, optind++);
    }
    else if (strcmp (argvec[optind], "--net") == 0)
    {
      modnet = getoptval (argcount, argvec, optind++);
    }
    else if (strcmp (argvec[optind], "--sta") == 0)
    {
      modsta = getoptval (argcount, argvec, optind++);
    }
    else if (strcmp (argvec[optind], "--loc") == 0)
    {
      modloc = getoptval (argcount, argvec, optind++);
    }
    else if (strcmp (argvec[optind], "--chan") == 0)
    {
      modchan = getoptval (argcount, argvec, optind++);
    }
    else if (strcmp (argvec[optind], "--quality") == 0)
    {
      tptr       = getoptval (argcount, argvec, optind++);
      modquality = *tptr;

      if (!MS2_ISDATAINDICATOR (modquality))
        fprintf (stderr, "WARNING: '%c' is not a recognized data quality indicator\n", modquality);
    }
    else if (strcmp (argvec[optind], "--timeshift") == 0)
    {
      modtimeshift = strtod (getoptval (argcount, argvec, optind++), NULL);
    }
    else if (strcmp (argvec[optind], "--timecorr") == 0)
    {
      modtimecorr = strtod (getoptval (argcount, argvec, optind++), NULL);
    }
    else if (strcmp (argvec[optind], "--cc") == 0)
    {
      ccfilename = getoptval (argcount, argvec, optind++);
    }
    else if (strcmp (argvec[optind], "--samprate") == 0)
    {
      modsamprate = strtod (getoptval (argcount, argvec, optind++), NULL);
    }
    else if (strcmp (argvec[optind], "--encoding") == 0)
    {
      modencoding = strtol (getoptval (argcount, argvec, optind++), NULL, 10);

      if (modencoding < 0 || modencoding > 31)
      {
        fprintf (stderr, "ERROR, unrecognized encoding format: '%d'\n", modencoding);
        return -1;
      }
    }
    else if (strcmp (argvec[optind], "--timingquality") == 0)
    {
      modtimingquality = strtol (getoptval (argcount, argvec, optind++), NULL, 10);

      if (modtimingquality < 0 || modtimingquality > 100)
      {
        fprintf (stderr, "ERROR, timing quality must be 0 to 100\n");
        return -1;
      }
    }
    else if (strncmp (argvec[optind], "-", 1) == 0 &&
             strlen (argvec[optind]) > 1)
    {
      fprintf (stderr, "ERROR Unknown option: %s\n", argvec[optind]);
      exit (1);
    }
    else
    {
      addfile (argvec[optind]);
    }
  }

  /* Make sure input file(s) were specified */
  if (filelist == 0)
  {
    fprintf (stderr, "No input files were specified\n\n");
    fprintf (stderr, "%s version %s\n\n", PACKAGE, VERSION);
    fprintf (stderr, "Try %s -h for usage\n", PACKAGE);
    exit (1);
  }

  /* Overwrite input data records if no output file(s) specified */
  if (!outputfile && !overwriteinput)
  {
    fprintf (stderr, "No output options were specified\n\n");
    fprintf (stderr, "%s version %s\n\n", PACKAGE, VERSION);
    fprintf (stderr, "Try %s -h for usage\n", PACKAGE);
    exit (1);
  }

  /* Expand match pattern from a file if prefixed by '@' */
  if (matchpattern)
  {
    if (*matchpattern == '@')
    {
      tptr         = matchpattern + 1; /* Skip the @ sign */
      matchpattern = 0;

      if (readregexfile (tptr, &matchpattern) <= 0)
      {
        fprintf (stderr, "ERROR reading match pattern regex file\n");
        exit (1);
      }
    }
  }

  /* Expand reject pattern from a file if prefixed by '@' */
  if (rejectpattern)
  {
    if (*rejectpattern == '@')
    {
      tptr          = rejectpattern + 1; /* Skip the @ sign */
      rejectpattern = 0;

      if (readregexfile (tptr, &rejectpattern) <= 0)
      {
        fprintf (stderr, "ERROR reading reject pattern regex file\n");
        exit (1);
      }
    }
  }

  /* Compile match and reject patterns */
  if (matchpattern)
  {
    match = (regex_t *)malloc (sizeof (regex_t));

    if (regcomp (match, matchpattern, REG_EXTENDED) != 0)
    {
      fprintf (stderr, "ERROR compiling match regex: '%s'\n", matchpattern);
    }
  }

  if (rejectpattern)
  {
    reject = (regex_t *)malloc (sizeof (regex_t));

    if (regcomp (reject, rejectpattern, REG_EXTENDED) != 0)
    {
      fprintf (stderr, "ERROR compiling reject regex: '%s'\n", rejectpattern);
    }
  }

  /* Read clock correction parameter file */
  if (ccfilename)
  {
    if (verbose)
      fprintf (stderr, "Reading clock correction parameters from %s\n", ccfilename);

    if ((cc_config = read_cc_config (ccfilename)) == NULL)
    {
      fprintf (stderr, "ERROR reading clock correction configuration: '%s'\n", ccfilename);
      exit (1);
    }

    if (modtimecorr)
      fprintf (stderr, "WARNING: --cc replaces the time correction value set by --timecorr\n");
  }

  /* Report the program version */
  if (verbose)
    fprintf (stderr, "%s version: %s\n", PACKAGE, VERSION);

  return 0;
} /* End of processparam() */

/***************************************************************************
 * getoptval:
 * Return the value to a command line option; checking that the value is
 * itself not an option (starting with '-') and is not past the end of
 * the argument list.
 *
 * argcount: total arguments in argvec
 * argvec: argument list
 * argopt: index of option to process, value is expected to be at argopt+1
 *
 * Returns value on success and exits with error message on failure
 ***************************************************************************/
static char *
getoptval (int argcount, char **argvec, int argopt)
{
  if (argvec == NULL || argvec[argopt] == NULL)
  {
    fprintf (stderr, "ERROR getoptval(): NULL option requested\n");
    exit (1);
    return 0;
  }

  /* Special case of '-o -' usage */
  if ((argopt + 1) < argcount && strcmp (argvec[argopt], "-o") == 0)
    if (strcmp (argvec[argopt + 1], "-") == 0)
      return argvec[argopt + 1];

  /* Special case of '--timeshift -X' */
  if ((argopt + 1) < argcount && strcmp (argvec[argopt], "--timeshift") == 0)
    if (lisnumber (argvec[argopt + 1]))
      return argvec[argopt + 1];

  if ((argopt + 1) < argcount && *argvec[argopt + 1] != '-')
    return argvec[argopt + 1];

  fprintf (stderr, "ERROR Option %s requires a value, try -h for usage\n", argvec[argopt]);
  exit (1);
  return 0;
} /* End of getoptval() */

/***************************************************************************
 * lisnumber:
 *
 * Test if the string is all digits allowing an initial minus sign and
 * any number of dots (.).
 *
 * Return 0 if not a number otherwise 1.
 ***************************************************************************/
static int
lisnumber (char *number)
{
  int idx = 0;

  while (*(number + idx))
  {
    if (idx == 0 && *(number + idx) == '-')
    {
      idx++;
      continue;
    }

    if (!isdigit ((int)*(number + idx)) && *(number + idx) != '.')
    {
      return 0;
    }

    idx++;
  }

  return 1;
} /* End of lisnumber() */

/***************************************************************************
 * addfile:
 *
 * Add file to end of the global file list (filelist).
 ***************************************************************************/
static void
addfile (char *filename)
{
  Filelink *lastlp, *newlp;

  if (filename == NULL)
  {
    fprintf (stderr, "addfile(): No file name specified\n");
    return;
  }

  lastlp = filelist;
  while (lastlp != 0)
  {
    if (lastlp->next == 0)
      break;

    lastlp = lastlp->next;
  }

  newlp           = (Filelink *)malloc (sizeof (Filelink));
  newlp->filename = strdup (filename);
  newlp->next     = 0;

  if (lastlp == 0)
    filelist = newlp;
  else
    lastlp->next = newlp;

} /* End of addfile() */

/***************************************************************************
 * readregexfile:
 *
 * Read a list of regular expressions from a file and combine them
 * into a single, compound expression which is returned in *pppattern.
 * The return buffer is reallocated as need to hold the growing
 * pattern.  When called *pppattern should not point to any associated
 * memory.
 *
 * Returns the number of regexes parsed from the file or -1 on error.
 ***************************************************************************/
static int
readregexfile (char *regexfile, char **pppattern)
{
  FILE *fp;
  char line[1024];
  char linepattern[1024];
  int regexcnt = 0;
  int newpatternsize;

  /* Open the regex list file */
  if ((fp = fopen (regexfile, "rb")) == NULL)
  {
    fprintf (stderr, "ERROR opening regex list file %s: %s\n",
             regexfile, strerror (errno));
    return -1;
  }

  if (verbose)
    fprintf (stderr, "Reading regex list from %s\n", regexfile);

  *pppattern = NULL;

  while ((fgets (line, sizeof (line), fp)) != NULL)
  {
    /* Trim spaces and skip if empty lines */
    if (sscanf (line, " %s ", linepattern) != 1)
      continue;

    /* Skip comment lines */
    if (*linepattern == '#')
      continue;

    regexcnt++;

    /* Add regex to compound regex */
    if (*pppattern)
    {
      newpatternsize = strlen (*pppattern) + strlen (linepattern) + 4;
      *pppattern     = realloc (*pppattern, newpatternsize);
      snprintf (*pppattern, newpatternsize, "%s|(%s)", *pppattern, linepattern);
    }
    else
    {
      newpatternsize = strlen (linepattern) + 3;
      *pppattern     = realloc (*pppattern, newpatternsize);
      snprintf (*pppattern, newpatternsize, "(%s)", linepattern);
    }
  }

  fclose (fp);

  return regexcnt;
} /* End readregexfile() */

/***************************************************************************
 * freefilelist:
 *
 * Free all memory assocated with global file list.
 ***************************************************************************/
static void
freefilelist (void)
{
  Filelink *flp, *nextflp;

  flp = filelist;

  while (flp)
  {
    nextflp = flp->next;
    free (flp);
    flp = nextflp;
  }

  filelist = 0;

  return;
} /* End of freefilelist() */

/***************************************************************************
 * usage():
 * Print the usage message.
 ***************************************************************************/
static void
usage (void)
{
  fprintf (stderr, "%s - Modify miniSEED data: %s\n\n", PACKAGE, VERSION);
  fprintf (stderr, "Usage: %s [options] file1 [file2] [file3] ...\n\n", PACKAGE);
  fprintf (stderr,
           " ## Options ##\n"
           " -V           Report program version\n"
           " -h           Show this usage message\n"
           " -H           Show usage message with 'format' details (see -A option)\n"
           " -v           Be more verbose, multiple flags can be used\n"
           " -s           Print a basic summary after reading all input files\n"
           "\n"
           " ## Data selection options ##\n"
           " -ts time     Limit to records that start after time\n"
           " -te time     Limit to records that end before time\n"
           " -tsc time    Limit to records that contain or start after time\n"
           " -tec time    Limit to records that contain or end before time\n"
           " -M match     Limit to records matching the specified regular expression\n"
           " -R reject    Limit to records not matchint the specfied regular expression\n"
           "                Matching against the FDSN SourceID: 'FDSN:NET_STA_LOC_B_S_SS'\n"
           "\n"
           " ## Modification options ##\n"
           " --net code             Change the network code\n"
           " --sta code             Change the station code\n"
           " --loc id               Change the location id\n"
           " --chan codes           Change the channel codes\n"
           " --quality [DRQM]       Change the data record indicator/quality code\n"
           " --timeshift secs       Shift the time base by a specified number of seconds\n"
           " --timecorr secs        Change the time correction and apply to the time stamp\n"
           " --samprate sps         Change the sample rate (both nominal and actual)\n"
           " --encoding enc         Change the data encoding value (0-31)\n"
           " --timingquality %%     Change the timing quality value (0-100 percent)\n"
           " --cc file              Apply clock correction using parameters from file\n"
           "\n"
           " ## Output options ##\n"
           " -i           Modify the input files in-place\n"
           " -o file      Specify a single output file\n"
           " -A format    Write all records is a custom directory/file layout (try -H)\n"
           "\n"
           " file#        Files(s) of miniSEED records for input\n"
           "\n"
           " ## Clock correction (--cc option) ##\n"
           " Sets the record time correction and start time according to the\n"
           " clock drift specified in a file with the following format:\n"
           "\n"
           "   type: {type_value}\n"
           "   {instrument_time_0}   {reference_time_0}\n"
           "   {instrument_time_1}   {reference_time_1}\n"
           "   ...\n"
           "\n"
           " Possible {type_value}s:\n"
           "   type: piecewise_linear\n"
           "   type: cubic_spline\n"
           "   type: polynomial a0 a1 a2 a3...\n"
           "\n"
           " {*_time_*} format: YYYY-MM-DDThh:mm:ss[.fffff]Z\n"
           "\n");
} /* End of usage() */
