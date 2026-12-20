# LPC review, area by area

1. **Power.** The CTRL's rails: when each goes on and off, and what ends it if the LPC1768 hangs, the link is dead or `$f7` is
   lost. Capacitors and settle times (card 1 s, modem rail 3 s off). Anything still writing when power goes.
2. **Battery going and coming back.** Brownout during a send, a card write, a flash erase, an update; flat for days and back:
   CTRL clock and rain total, first slot, records sent after it. Low battery mode (`power_check`, `power_held` in main.c): can it
   start without a real loss, or stay on with a good battery?
3. **Restarts.** Crash, stack, stuck task, watchdog on each chip alone and on both. `.noinit` copies on the CTRL, GPREG0-4 on
   the LPC1768. A slot run again must not make a second, different record.
4. **Tasks and locks.** The two locks without a limit: can what is inside wait on the card, modem or the other lock? Flash
   commands run with interrupts off from RAM: how long, and what is missed (UART bytes, ticks, CTRL frames)?
5. **Modem (SIM7600 on the LPC1768).** Boot, SIM, registration, APN, socket, HTTP, SMS; answers split or damaged (2G bursts disturb
   the serial line); the 2 KB receive buffer; unasked lines; a server that closes without an answer; 4G to 2G policy with
   and without a card.
6. **CTRL link.** Frames with and without check, cut, repeated, late; an older CTRL with a newer main firmware and the other way.
7. **Records.** Flash log: page wrap, half-erased sector, torn page, marks for sent, queued, outage. Card: out, in, full, slow,
   broken, another unit's, old state files. Flash and card disagreeing: which one is believed, and why?
8. **Clock and rain day.** DS1338 silent or stuck, software clock, set by hand, 08:45 change, month and year end; CUM_RF never
   falls; tips during a restart; 500 ms rebound rule.
9. **Updates.** Main by office and card, CTRL by office and card and ROM loader; power cut at each step; wrong type; trial and
   going back; not together with an erase; not close to a slot.
10. **Remote control.** SMS and office: who, age, twice, two in one slot, signatures, STOP and the way back.
11. **Room.** Flash and RAM left in all three types; worst stack; buffers against the longest input; flash wear per sector.
12. **LPC845.** ADC, I2C and UART waits on a flag: what ends them? (the 60 s watchdog, for the two ADC waits); interrupts and
   the main loop sharing more than one byte.
13. **What the office sees.** Are faults visible there before a visit is needed?

## How to judge a finding

Report it only with: file and line; the exact order of events (task, slot, clock, battery, modem, card); what is lost or
stuck; what gets the unit out of it. "Could be cleaner" is not a finding. Say which configurations it is true for.
