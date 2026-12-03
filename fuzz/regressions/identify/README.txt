Crash and hang reproducers for fuzz_identify (format identification).
Each file is a complete fuzz input: byte 0 selects the file name, the rest is
the file head. The full test tier replays every file here.
