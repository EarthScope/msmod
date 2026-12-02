# miniSEED Modifier - perform stream-based miniSEED modifications

1. [Synopsis](#synopsis)
1. [Description](#description)
1. [Options](#options)
1. [Clock Correction Input File Format](#clock-correction-input-file-format)
1. [Clock Correction Input File Examples](#clock-correction-input-file-examples)
1. [Author](#author)

## <a id="synopsis">Synopsis</a>

```
msmod [options] file1 [file2 file3 ...]
```

## <a id="description">Description</a>

<b>msmod</b> is a general purpose miniSEED modification processor. miniSEED records are read from each input file and modified as specified and written back out in a serial-manner.  Each modification is applied to all processed records.

If '-' is specified standard input will be read.  Multiple input files will be processed in the order specified.

The header of each record processed is repacked regardless of selected modifications, this repacking includes normalization of the sampling rate fields (e.g. a factor of 32760 and multiplier of -819 will be converted to a factor of 40 and multiplier of 1).  The repacking might also change the offsets to any included blockettes if they were not packed in tight sequence, the order of the blockettes will be preserved.

When a input file is full miniSEED including both miniSEED headers and data records all of the headers will be skipped and completely unprocessed.

## <a id="options">Options</a>

- <b>-V</b>
  Print program version and exit.

- <b>-h/-H</b>
  Print program usage and exit, if -H is specified additional details regarding output to user-defined archive structures (see -A).

- <b>-v</b>
  Be more verbose.  This flag can be used multiple times ("-v -v" or "-vv") for more verbosity.

- <b>-s</b>
  Print a basic summary including the number of records and the number of samples they included after processing all input records.

- -ts <i>time</i>
  Limit processing to miniSEED records that start after <i>time</i>.

- -te <i>time</i>
  Limit processing to miniSEED records that end before <i>time</i>.

- -tsc <i>time</i>
  Limit processing to miniSEED records that contain or start after <i>time</i>.

- -tec <i>time</i>
  Limit processing to miniSEED records that contain or end before <i>time</i>.

- -M <i>match</i>
  Limit processing to miniSEED records that match the <i>match</i> regular expression.  For each input record a source name string composed of 'NET_STA_LOC_CHAN_QUAL' is created and compared to the regular expression.

- -R <i>reject</i>
  Limit processing to miniSEED records that do not match the <i>reject</i> regular expression.  For each input record a source name string composed of 'NET_STA_LOC_CHAN_QUAL' is created and compared to the regular expression.

- <b>-i</b>
  Modify input records in-place by writing modified records back to the input files.

- -o <i>outfile</i>
  Write all processed miniSEED records to <i>outfile</i>.

- <b>--net code</b>
  Specify a new network code.

- <b>--sta code</b>
  Specify a new station code.

- <b>--loc id</b>
  Specify a new location id.

- <b>--chan codes</b>
  Specify new channel codes.  A dot (.) will be interpreted as the same character as the input channel name, for example, "L.." can be specified to only replace the first code with 'L' and leave the other two codes as they are.

- <b>--quality [DRMQ]</b>
  Specify a new header/quality identifier, can be either 'D', 'R', 'M', or 'Q'.

- <b>--timeshift secs</b>
  Specify a time shift in seconds to apply to record start times.  This value can be positive or negative and is not stored in the record as a time correction.

- <b>--timecorr secs</b>
  Change the value of the time correction field in the headers and apply the correction to the record start times.  This is similar to <i>--timecorr</i> except that the correction is stored in the header and bit 1 of the activity flags (field 12) will be set to indicate the correction has been applied.

- <b>--samprate sps</b>
  Specify new sampling rate in samples per second.  This will be applied to both the nominal and actual (if present) sampling rate fields.

- <b>--encoding encoding</b>
  Chanage the Blockette 1000 data encoding format field.  Valid values are included in the SEED manual documentation for Blockette 1000.

- <b>--timingquality percent</b>
  Chanage the Blockette 1001 timing quality field, valid values are 0 to 100 percent.  Further description is included in the SEED manual documentation for Blockette 1001.

- <b>--cc CCFILENAME</b>
  Apply clock correction using parameters from CCFILENAME. The option sets the time correction and modifies the start time in every record according to a clock drift specified in the clock correction input file. The clock correction input file format is described in a section below.

  Any existing time correction value is replaced.  For miniSEED 2 records the correction is stored in the fixed header time correction field and bit 1 of the activity flags is set to indicate it has been applied; for miniSEED 3 records it is stored in the <i>/FDSN/Time/Correction</i> extra header.

  Clock correction activity is logged to standard error.  For each modified miniSEED record, the following information is logged in the columns:

  ```
  	       RecNo: the record number
  	       Instrument time: original instrument time (ISO8601)
  	       Corrected to reference: corrected time (ISO8601)
  	       Corrected-Instrument: corrected time minus instrument time (s)
  	       Instrument-sync_inst[0]: instrument time - instrument_time_0 (s)
  ```

## <a id="clock-correction-input-file-format">Clock Correction Input File Format</a>

Clock correction input file format is:

```

	       type: {type_value}
	       {instrument_time_0}   {reference_time_0}
	       {instrument_time_1}   {reference_time_1}
	       ....

```

The times in each column must monotonically increase and the {instrument_time}s must cover the time range of the miniSEED file(s). {*_time_*} format is yyyy-mm-ddTHH:MM:SS(.FFFFF)Z. Comment lines start with '#' and have no effect on processing. Possible {type value}s  are:

```
  type: piecewise_linear
	       shifts instrument_time to reference_time for each provided value,
	       linearly interpolates in between
  type: cubic_spline
	       shifts instrument_time to reference_time for each provided value,
	       cubic spline interpolation in between
  type: polynomial a0 a1 a2 a3...
	       sets corrected_time = instrument_time_0 + a0 + a1*delta + a2*delta**2 + ...,
	       where delta = instrument_time - instrument_time_0.
               {instrument_time_n} and {reference_time_n} are used to validate results
```

## <a id="clock-correction-input-file-examples">Clock Correction Input File Examples</a>

```
type: cubic_spline
# Instrument time        Reference time
2022-01-01T00:00:00Z     2022-01-01T00:00:00Z
2022-06-01T00:00:00Z     2022-06-01T00:00:00.1Z
2023-01-01T00:00:00Z     2023-01-01T00:00:01.5Z

type: polynomial 0.001 3.38e-9 1.4e-15
# Instrument time        Reference time
2022-01-01T00:00:00Z     2022-01-01T00:00:00.001Z
2022-07-01T00:00:00Z     2022-07-01T00:00:00.396Z
2023-01-01T00:00:00Z     2023-01-01T00:00:01.500Z
```

## <a id="author">Author</a>

```
Chad Trabant
EarthScope Data Services
```

---

*Generated from man page dated 2026/05/09.*
