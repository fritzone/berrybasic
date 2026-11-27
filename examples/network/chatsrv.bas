10 REM CHATSRV - a tiny TCP server: connect with  telnet <pi-address> 2323
20 REM (or nc). Each line you type is answered; "quit" hangs up, "time" and
30 REM "ip" answer questions. One visitor at a time, Ctrl+C stops the server.
40 IF NETIP$ = "" THEN PRINT "Waiting for the network..." : t = TIME : REPEAT : UNTIL NETIP$ <> "" OR TIME - t > 1000
50 server = NETLISTEN(2323) : started = TIME
60 PRINT "Listening on "; NETIP$; " port 2323"
70 REPEAT
80   c = NETACCEPT(server)
90   PRINT "Visitor from "; NETPEER$(c)
100   NETPRINT c, "Hello from BerryBasiC! Type something (quit to leave)."
110   REPEAT
120     l$ = NETLINE$(c)
130     IF NETEOF(c) THEN l$ = "quit"
140     PRINT "  > "; l$
150     CASE LOWER$(TRIM$(l$)) OF
160       WHEN "quit": NETPRINT c, "Bye!"
170       WHEN "time": NETPRINT c, "Serving for "; (TIME - started) DIV 100; " seconds"
180       WHEN "ip":   NETPRINT c, "You are "; NETPEER$(c); ", I am "; NETIP$
190       OTHERWISE:   NETPRINT c, "You said: "; l$
200     ENDCASE
210   UNTIL LOWER$(TRIM$(l$)) = "quit"
220   NETCLOSE c
230   PRINT "Visitor left"
240 UNTIL FALSE
