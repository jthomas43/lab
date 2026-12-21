' Runs start-agent.sh under Git Bash with no window. Create the task that
' runs this at logon, once, from a command prompt:
'
'   schtasks /Create /TN lab-agent /SC ONLOGON /TR "wscript.exe %USERPROFILE%\.lab\start-agent.vbs"
'
' Start it now with: schtasks /Run /TN lab-agent
Set shell = CreateObject("WScript.Shell")
lab = shell.ExpandEnvironmentStrings("%USERPROFILE%") & "\.lab"
shell.Run """C:\Program Files\Git\bin\bash.exe"" -l """ & lab & "\start-agent.sh""", 0, False
