#!/bin/sh
# Keeps a Windows device connected to the lab server.
#
# Started at logon by the scheduled task "lab-agent", through start-agent.vbs,
# which only hides the window. Run under Git Bash so that the commands the lab
# sends find sh and the other Unix tools on PATH.
#
# Edit the CHANGE-ME values and put this file in %USERPROFILE%\.lab, next to
# lab-agent.exe, start-agent.vbs and the key that `lab device add ID` printed
# (in a file named key). The log is agent.log there.
cd "$HOME/.lab" || exit 1
exec ./lab-agent.exe connect --id CHANGE-ME --server CHANGE-ME:8443 --key key >>agent.log 2>&1
