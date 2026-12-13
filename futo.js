import Gio from 'gi://Gio';
import GLib from 'gi://GLib';
import GLibUnix from 'gi://GLibUnix';

const MAX_FRAME = 256 * 1024;
const encoder = new TextEncoder();
const decoder = new TextDecoder('utf-8', { fatal: true });

export function futoArgs(mode) {
    const dir = GLib.build_filenamev([GLib.get_user_data_dir(), 'tabula-futo']);
    const name = `tabula-futo-${mode}`;
    const local = GLib.build_filenamev([dir, name]);
    const bin = GLib.file_test(local, GLib.FileTest.IS_EXECUTABLE) ? local : GLib.find_program_in_path(name);
    const assets = GLib.build_filenamev([dir, mode === 'swipe' ? 'swipe' : 'asr4all-m-gptq-Q8_0.gguf']);
    return bin && GLib.file_test(assets, mode === 'swipe' ? GLib.FileTest.IS_DIR : GLib.FileTest.IS_REGULAR)
        ? [bin, assets] : null;
}

// One owned child, with bounded framing even when the child never sends a newline.
export class FutoPipe {
    constructor(argv, onMessage, onExit) {
        this._proc = Gio.Subprocess.new(argv,
            Gio.SubprocessFlags.STDIN_PIPE | Gio.SubprocessFlags.STDOUT_PIPE | Gio.SubprocessFlags.STDERR_SILENCE);
        this._cancel = new Gio.Cancellable();
        this._in = this._proc.get_stdin_pipe();
        this._out = this._proc.get_stdout_pipe();
        this._frame = new Uint8Array(MAX_FRAME);
        this._used = 0;
        this._onMessage = onMessage;
        this._onExit = onExit;
        try {
            GLibUnix.set_fd_nonblocking(this._in.get_fd(), true);
            GLibUnix.set_fd_nonblocking(this._out.get_fd(), true);
            this._read();
        } catch (error) {
            this.close();
            throw error;
        }
    }

    send(message) {
        const bytes = encoder.encode(`${JSON.stringify(message)}\n`);
        if (this._closed || this._writing || bytes.length > MAX_FRAME)
            return false;
        this._writing = true;
        this._in.write_all_async(bytes, GLib.PRIORITY_DEFAULT, this._cancel, (stream, result) => {
            this._writing = false;
            try {
                stream.write_all_finish(result);
            } catch (e) {
                this._fail();
            }
        });
        return true;
    }

    _read() {
        this._out.read_bytes_async(4096, GLib.PRIORITY_DEFAULT, this._cancel, (stream, result) => {
            if (this._closed)
                return;
            try {
                const bytes = stream.read_bytes_finish(result).get_data();
                if (!bytes.length) {
                    this._fail();
                    return;
                }
                for (const byte of bytes) {
                    if (byte === 10) {
                        const msg = JSON.parse(decoder.decode(this._frame.subarray(0, this._used)));
                        this._used = 0;
                        if (!msg || typeof msg !== 'object' || Array.isArray(msg)) {
                            this._fail();
                            return;
                        }
                        this._onMessage(msg);
                        if (this._closed)
                            return;
                    } else if (this._used === MAX_FRAME) {
                        this._fail();
                        return;
                    } else {
                        this._frame[this._used++] = byte;
                    }
                }
                this._read();
            } catch (e) {
                this._fail();
            }
        });
    }

    _fail() {
        if (this._closed)
            return;
        const notify = this._onExit;
        this.close();
        notify();
    }

    close() {
        if (this._closed)
            return;
        this._closed = true;
        this._onMessage = this._onExit = null;
        this._frame.fill(0);
        this._cancel.cancel();
        this._proc.force_exit();
        this._proc.wait_async(null, (proc, result) => proc.wait_finish(result));
    }
}
