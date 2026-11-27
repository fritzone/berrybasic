10 REM NETINFO - show the network setup and ping a few hosts
20 NETSTAT
30 PRINT
40 IF NETIP$ = "" THEN PRINT "No address yet - is the cable plugged in?" : END
50 REPEAT
60   READ h$
70   IF h$ <> "" THEN PROCping(h$)
80 UNTIL h$ = ""
90 END
100 DATA localhost, 1.1.1.1, example.com, ""
110 DEF PROCping(h$)
120 LOCAL ip$, t
130 ip$ = NETRESOLVE$(h$)
140 IF ip$ = "" THEN PRINT h$; ": unknown host" : ENDPROC
150 t = NETPING(ip$)
160 IF t < 0 THEN PRINT h$; " ("; ip$; "): no answer" ELSE PRINT h$; " ("; ip$; "): "; t; " ms"
170 ENDPROC
