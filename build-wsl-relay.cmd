@echo off
rem Build only the UDP relay used by WSL NAT with Windows Tailscale.
rem Run in a Visual Studio 2022 Developer Command Prompt on Windows.
if not exist bin mkdir bin
cl /nologo /EHsc /std:c++17 /utf-8 /O2 /MT /Fe:bin\h3chat-relay-win.exe src\udp_relay_win.cpp /link ws2_32.lib
if errorlevel 1 exit /b 1
