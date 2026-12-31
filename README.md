# The lab

Lab for running network tests with real devices. There are three components: an Agent,
which runs on devices; the server, which manages devices; and the Commander, a CLI that 
connects to the server runs tests. As tests are run, devices and networks
are leased from the server, to prevent two tests running simultaneously on the same
devices or networks and confounding the results.

## Install Commander

Debian or Ubuntu

```
sudo apt update
sudo apt install -y git make gcc libc6-dev libsqlite3-dev sqlite3 python3 iperf3
# you may also want to install cross compilers for tests that build and push cross-platform binaries
# sudo apt install -y gcc-x86-64-linux-gnu gcc-aarch64-linux-gnu gcc-mingw-w64-x86-64 musl-tools`)
git clone REPO-URL commander
cd commander
make -C src
bin/lab migrate
chmod 600 lab.db*
sed "s|LAB-USER|$USER|g; s|LAB-DIR|$PWD|g" services/lab-server.service \
    | sudo tee /etc/systemd/system/lab-server.service >/dev/null
sudo install bin/reflector /usr/local/bin/lab-reflector
sudo cp services/lab-reflector.service /etc/systemd/system/
sudo systemctl daemon-reload
sudo systemctl enable --now lab-server lab-reflector
echo 'export LAB_REFLECTORS=PUBLIC-IP:4701,PUBLIC-IP:4702' >> ~/.profile
bin/lab devices
```

You may need to open ports TCP/8443 for the lab-server and UDP/4701-4702
for reflectors that are used to determine NAT type.

## Install Agent (add a device)

Every device has an id and its own secret key. On the commander:

```
bin/lab network add NETWORK --kind KIND     # once per network: the uplink its devices share
(umask 077; bin/lab device add ID --kind KIND --network NETWORK > ID.key)
```

The key is printed once, on stdout. `bin/lab device rekey ID` issues a new
one. Then put the agent and the key on the device and start it:

```
lab-agent connect --id ID --server HOST:8443 --key FILE
```

`bin/lab devices` shows the device as online once it has connected.

### Linux

TODO: a script for this.

1. Create a user for the agent (`lab`), with no sudo.
2. Copy `agents/linux-ARCH/lab-agent` to `/home/lab/.lab/lab-agent`.
3. Put the key in `/home/lab/.lab/key`, mode 600.
4. Fill in `services/lab-agent.service`, install it as
   `/etc/systemd/system/lab-agent.service`, then
   `sudo systemctl enable --now lab-agent`.

A device on the commander itself, for trying things out:

```
agents/linux-$(uname -m)/lab-agent connect --id ID --server 127.0.0.1:8443 --key ID.key
```

### Android

Build the app with `src/android/build.sh` (TODO: what it needs installed),
then with the phone attached over USB:

```
adb install -r agents/android-aarch64/lab-agent.apk
adb shell am start -n net.lab.agent/.MainActivity \
    --es id ID --es server HOST:8443 --es key "$(bin/lab device add ID --kind phone)" --ez start true
```

The same three fields are on the app's screen.

TODO: battery settings, start at boot.

### Windows

Needs Git for Windows, so commands find `sh`.

1. Copy `agents/windows-x86_64/lab-agent.exe` to `%USERPROFILE%\.lab\`.
2. Put the key in `%USERPROFILE%\.lab\key`.
3. Copy `services/windows/start-agent.sh` and `start-agent.vbs` there too,
   and fill in the device's id and the server's address in `start-agent.sh`.
4. Create the task that starts the agent at logon, and start it now. From a
   command prompt:
   ```
   schtasks /Create /TN lab-agent /SC ONLOGON /TR "wscript.exe %USERPROFILE%\.lab\start-agent.vbs"
   schtasks /Run /TN lab-agent
   ```

The log is `%USERPROFILE%\.lab\agent.log`. The agent runs only while that
user is logged on.

### iPhone

TODO. Not started. It will be a test app with the tests built in, since an
iOS app cannot start other programs.

### iOS

TODO.

## Running tests

```
tests/ping.py SENDER RECEIVER
tests/iperf.py SENDER RECEIVER --time 30
tests/udxperf.py SENDER RECEIVER --libudx ~/libudx
tests/hyperbeam.py SENDER RECEIVER --size 1G
bin/lab test list
```

Each run gets a directory under `results/` with `manifest.json` (what was
run) and `result.json` (what was measured).

One command on one device:

```
bin/lab exec DEVICE -- uname -a
bin/lab push DEVICE LOCAL REMOTE
bin/lab pull DEVICE REMOTE
bin/lab sh DEVICE            # a shell in this terminal (Linux and Android); ~. leaves
```

These are part of no test: they take nothing, are not recorded, and work on
a device while a test is using it.

TODO: what "busy" means (a test holds its devices and their networks until
it ends), exit statuses.

## Writing New Tests

A test is a Python program. It takes its devices when it starts and holds
them until it exits; the server then has the devices kill whatever the test
left running. `tests/ping.py` is the smallest complete one.

```python
import labtest

def run():
    test_dir = labtest.start("mytest", ["dev1", "dev2"])
    code, out = labtest.remote("dev1", "uname -a")
    labtest.write_result(test_dir, {"uname": out})

labtest.main(run)
```

TODO: `labtest.spawn` for a command that runs in the background (a server),
`labtest.push`, `labtest.reach` for the address to use between two devices,
`labtest.measure` for numbers, the manifest.

### Example Walkthrough - performance testing MAX_PENDING_ACKS in libudx

`UDX_MAX_PENDING_ACKS` (`src/udx.c` in libudx, 1 today) is how many packets
a stream may receive before it must send an ack. The question: does a larger
value change throughput?

TODO: write this up with real numbers. The outline:

1. Make a second checkout with the change:
   ```
   git -C ~/libudx worktree add ~/libudx-acks
   sed -i 's/UDX_MAX_PENDING_ACKS     1/UDX_MAX_PENDING_ACKS     4/' ~/libudx-acks/src/udx.c
   ```
2. Run both, back to back, on the same pair:
   ```
   tests/udxperf.py dev1 win1 --libudx ~/libudx
   tests/udxperf.py dev1 win1 --libudx ~/libudx-acks
   ```
   The manifest of each run records the commit and whether the tree had
   uncommitted changes.
3. Repeat enough times, alternating, to see past the noise.
4. Compare the `result.json` files.

## Security

- A device's key is a secret: whoever reads it can connect as that device.
  The only copy on the commander is in `lab.db`.
- Whoever can open the server's unix socket can run commands on every
  device.
- An agent runs whatever the server sends, as the user it was started as.

## Developing

```
make -C src          # build everything the installed compilers allow
make -C src test     # the Noise handshake, then server, agents and lab together
```
