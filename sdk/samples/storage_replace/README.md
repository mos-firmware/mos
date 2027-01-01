# P1-08 sample: safe existing-destination replacement from an app's view.

`storage_replace.c` uses only the existing public ABI: write a complete
`note.tmp`, then call `file_rename("note.tmp", "note.txt")` without touching
or unlinking the live `note.txt`. The runtime rename wrapper replaces an
existing regular file safely and returns an error with the old file intact if
anything fails.

Simulator flow (`sim/run.sh storage_replace`): loads any persisted note, taps
Save A then Save B (each replaces an existing target), and shows the verified
result. Re-running with the same `MOS_SIM_DATA` reloads the saved note.
