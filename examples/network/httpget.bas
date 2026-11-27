10 REM HTTPGET - fetch a web page with the NET keywords (plain http://)
20 REM The host is a name or an address; DNS happens for you.
30 INPUT "Host (e.g. example.com): " host$
40 IF host$ = "" THEN host$ = "example.com"
50 INPUT "Path (Return for /): " path$
60 IF path$ = "" THEN path$ = "/"
70 TRY
80   c = NETCONNECT(host$, 80)
90 CATCH
100   PRINT "Can't reach "; host$; ": "; ERR$ : END
110 ENDTRY
120 NETPRINT c, "GET "; path$; " HTTP/1.0"
130 NETPRINT c, "Host: "; host$
140 NETPRINT c, "Connection: close"
150 NETPRINT c, ""
160 status$ = NETLINE$(c, 1000)
170 PRINT status$
180 REM Skip the headers: they end with an empty line
190 REPEAT : h$ = NETLINE$(c, 1000) : UNTIL h$ = "" OR NETEOF(c)
200 REM Then the body, line by line, until the server closes
210 REPEAT
220   l$ = NETLINE$(c, 1000)
230   PRINT l$
240 UNTIL NETEOF(c)
250 NETCLOSE c
