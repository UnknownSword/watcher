# Watcher Eyes
<img src="WatcherEye.png" alt="Watcher logo" width="512" height="512"/>

# Watcher
**Watcher** is a lightweight Linux directory monitor written in C.
watch a directory and its subdirectories, reporting
filesystem events with timestamps.

## Features

-   Recursive directory monitoring
-   Reports file and directory creation, deletion, modification, and
    move events
-   Timestamped terminal output
-   Stops cleanly with `Ctrl+C`

## Build

``` bash
gcc -std=c11 cnodel_watch.c -o watcher
```

## Usage

``` bash
./watcher /path/to/directory
```

## Screen shot
<img src="Screenshot.png" alt="Screenshot" width="1920" height="1080"/>
