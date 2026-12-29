//%attributes = {"invisible":true}
var $failures; $passed; $lines; $partition; $tokens; $matches; $values; $rows; $batch
var $readerResult; $text; $first; $second; $final; $report; $csv; $handle; $patternHandle; $writer; $crlf
$failures:=New collection:C1472
$passed:=0
$crlf:=Char:C90(13)+Char:C90(10)

// Lines
$text:="a"+$crlf+"b"+Char:C90(10)+"c"+Char:C90(13)
$lines:=Split_lines($text; Null)
If (($lines#Null) & ($lines.length=4) & ($lines[0]="a") & ($lines[1]="b") & ($lines[2]="c") & ($lines[3]=""))
	$passed:=$passed+1
Else
	$failures.push("lines")
End if

// Partition
$partition:=Split_partition("a::b::c"; "::"; 1; Null)
If (($partition#Null) & ($partition.found=True) & ($partition.before="a::b") & ($partition.separator="::") & ($partition.after="c") & ($partition.separatorStart=4))
	$passed:=$passed+1
Else
	$failures.push("partition")
End if

// Structured tokens with retained separators
$tokens:=Split_tokens("a,b,"; ","; 0; {retainSeparators: True})
If (($tokens#Null) & ($tokens.length=5) & ($tokens[0].kind="text") & ($tokens[0].text="a") & ($tokens[1].kind="delimiter") & ($tokens[1].start=1) & ($tokens[1].length=1) & ($tokens[4].text=""))
	$passed:=$passed+1
Else
	$failures.push("tokens")
End if

// Regex scan with captures
$matches:=Split_regex_scan("a1b22"; "(\\d)(x)?"; Null)
If (($matches#Null) & ($matches.length=3) & ($matches[0].text="1") & ($matches[0].start=1) & ($matches[0].groups.length=2) & ($matches[0].groups[0].matched=True) & ($matches[0].groups[1].matched=False))
	$passed:=$passed+1
Else
	$failures.push("regexScan")
End if

// Regex extract by capture group
$values:=Split_regex_extract("a1b22"; "(\\d)"; {group: 1})
If (($values#Null) & ($values.length=3) & ($values[0]="1") & ($values[1]="2") & ($values[2]="2"))
	$passed:=$passed+1
Else
	$failures.push("regexExtract")
End if

// Words and sentences
$values:=Split_words("Hello, world!"; "en"; Null)
If (($values#Null) & ($values.length=5) & ($values[0]="Hello") & ($values[1]=",") & ($values[2]=" ") & ($values[4]="!"))
	$passed:=$passed+1
Else
	$failures.push("words")
End if
$values:=Split_sentences("One. Two!"; "en"; Null)
If (($values#Null) & ($values.length=2) & ($values[0]="One. ") & ($values[1]="Two!"))
	$passed:=$passed+1
Else
	$failures.push("sentences")
End if

// Identifier splitting
$values:=Split_identifiers("customerOrderNumber"; Null)
If (($values#Null) & ($values.length=3) & ($values[0]="customer") & ($values[1]="Order") & ($values[2]="Number"))
	$passed:=$passed+1
Else
	$failures.push("identifiers")
End if
$values:=Split_identifiers("customerOrderNumber"; {structured: True})
If (($values#Null) & ($values.length=3) & ($values[0].text="customer") & ($values[0].start=0) & ($values[1].start=8))
	$passed:=$passed+1
Else
	$failures.push("identifiersStructured")
End if

// CSV parse with header, quoting and error location
$csv:=Split_csv_parse("a,b"+$crlf+"\"c,d\",\"e\"\"f\""+$crlf; {header: True})
If (($csv#Null) & ($csv.ok=True) & ($csv.header.length=2) & ($csv.header[0]="a") & ($csv.rows.length=1) & ($csv.rows[0][0]="c,d") & ($csv.rows[0][1]="e\"f"))
	$passed:=$passed+1
Else
	$failures.push("csvParse")
End if
$csv:=Split_csv_parse("\"a\"x,b"; Null)
If (($csv#Null) & ($csv.ok=False) & ($csv.error#Null) & ($csv.error.record=0) & ($csv.error.offset=3))
	$passed:=$passed+1
Else
	$failures.push("csvError")
End if

// CSV writer quoting and opt-in formula protection
$rows:=New collection:C1472(New collection:C1472("a"; "b,c"); New collection:C1472("=1+1"; ""))
$writer:=Split_csv_write($rows; {newline: "lf"; formulaProtection: True})
If ($writer=("a,\"b,c\""+Char:C90(10)+"'=1+1,"+Char:C90(10)))
	$passed:=$passed+1
Else
	$failures.push("csvWriter")
End if

// Incremental CSV reader across arbitrary chunk boundaries
$handle:=Split_csv_reader_open(Null)
$readerResult:=Split_csv_reader_feed($handle; "a,b"+Char:C90(13))
$first:=""
If (($readerResult#Null) & ($readerResult.done=False))
	$first:=JSON Stringify($readerResult)
End if
$readerResult:=Split_csv_reader_feed($handle; Char:C90(10)+"\"c,d\",e")
$second:=JSON Stringify($readerResult)
If (($readerResult#Null) & ($readerResult.records.length=1) & ($readerResult.records[0].fields[0]="a") & ($readerResult.records[0].fields[1]="b"))
	$passed:=$passed+1
Else
	$failures.push("csvReaderFeed")
End if
$readerResult:=Split_csv_reader_finish($handle)
$final:=JSON Stringify($readerResult)
If (($readerResult#Null) & ($readerResult.done=True) & ($readerResult.records.length=1) & ($readerResult.records[0].fields[0]="c,d") & ($readerResult.records[0].fields[1]="e"))
	$passed:=$passed+1
Else
	$failures.push("csvReaderFinish")
End if
If (Split_csv_reader_dispose($handle)=1)
	$passed:=$passed+1
Else
	$failures.push("csvReaderDispose")
End if

// Reusable compiled pattern, disposal and stale handle
$patternHandle:=Split_pattern_compile("(\\d)"; Null)
$values:=Split_pattern_split($patternHandle; "a1b2"; Null)
If (($values#Null) & ($values.length=3) & ($values[0]="a") & ($values[1]="b") & ($values[2]=""))
	$passed:=$passed+1
Else
	$failures.push("patternSplit")
End if
$matches:=Split_pattern_scan($patternHandle; "a1b2"; Null)
If (($matches#Null) & ($matches.length=2))
	$passed:=$passed+1
Else
	$failures.push("patternScan")
End if
If ((Split_pattern_dispose($patternHandle)=1) & (Split_pattern_dispose($patternHandle)=0))
	$passed:=$passed+1
Else
	$failures.push("patternDispose")
End if
$values:=Split_pattern_split($patternHandle; "a1b2"; Null)
If ($values=Null)
	$passed:=$passed+1
Else
	$failures.push("patternStale")
End if

// Bounded batch with per-item Null
$batch:=Split_batch(New collection:C1472("a1b"; "c2d"; 42); "\\d"; 0; Null)
If (($batch#Null) & ($batch.length=3) & ($batch[0].length=2) & ($batch[0][1]="b") & ($batch[1][0]="c") & ($batch[2]=Null))
	$passed:=$passed+1
Else
	$failures.push("batch")
End if

$report:=New object:C1471("passed"; $passed; "failures"; $failures; "feed"; $second; "finish"; $final)
LOG EVENT:C667(Into system standard outputs:K38:9; "SPLITTER_TOOLKIT="+JSON Stringify:C1217($report); Information message:K38:1)
