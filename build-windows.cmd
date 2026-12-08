@echo off
rem Run in a Visual Studio 2022 Developer Command Prompt on Windows.
if not exist bin mkdir bin
cl /nologo /EHsc /std:c++17 /utf-8 /O2 /MT /Fe:bin\h3chat-win.exe src\client_win.cpp /link winhttp.lib crypt32.lib
if errorlevel 1 exit /b 1
cl /nologo /EHsc /std:c++17 /utf-8 /O2 /MT /Fe:bin\h3chat-relay-win.exe src\udp_relay_win.cpp /link ws2_32.lib
