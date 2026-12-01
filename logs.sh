#!/bin/bash
# Download the loader/game logs (and the memory snapshots, if the watchdog wrote them) to the Desktop.
rm -f ~/Desktop/loader.txt ~/Desktop/game_log.txt ~/Desktop/mem_8202b000.bin ~/Desktop/data_dump.bin ~/Desktop/extra.bin ~/Desktop/loader_obj.bin
lftp -e "get /ux0:/data/baroque/loader.txt -o ~/Desktop/loader.txt; get /ux0:/data/baroque/game_log.txt -o ~/Desktop/game_log.txt; get /ux0:/data/baroque/mem_8202b000.bin -o ~/Desktop/mem_8202b000.bin; get /ux0:/data/baroque/data_dump.bin -o ~/Desktop/data_dump.bin; get /ux0:/data/baroque/extra.bin -o ~/Desktop/extra.bin; get /ux0:/data/baroque/loader_obj.bin -o ~/Desktop/loader_obj.bin; quit" ftp://192.168.0.19:1337 2>&1 | grep -v "550 File not found"
ls -l ~/Desktop/loader_obj.bin ~/Desktop/loader.txt ~/Desktop/mem_8202b000.bin ~/Desktop/data_dump.bin ~/Desktop/extra.bin 2>&1
head -1 ~/Desktop/loader.txt
