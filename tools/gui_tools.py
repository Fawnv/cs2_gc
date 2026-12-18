"""Entry point for the launcher's child processes (also used by PyInstaller)."""
import sys
import threading


def serve(server):
    # The launcher owns the write end. EOF also covers an unexpected launcher exit.
    def wait_for_close():
        try:
            sys.stdin.buffer.read(1)
        finally:
            server.shutdown()

    with server:
        # server_close waits for outstanding requests, including writes to the mod.
        server.daemon_threads = False
        threading.Thread(target=wait_for_close, daemon=True).start()
        print(f"GC_READY {server.server_port}", flush=True)
        server.serve_forever(poll_interval=0.2)


def main():
    for stream in (sys.stdout, sys.stderr):
        stream.reconfigure(encoding="utf-8", errors="replace", line_buffering=True)
    command = sys.argv.pop(1)
    if command == "skin":
        import skin_editor as tool
    elif command == "weapon":
        import weapon_editor as tool
    elif command == "music":
        import make_music_mod as tool
    elif command == "pack":
        import pack_mod as tool
    elif command == "bots":
        import make_bot_mod as tool
    else:
        sys.exit(f"Unknown tool: {command}")
    tool.main()


if __name__ == "__main__":
    main()
