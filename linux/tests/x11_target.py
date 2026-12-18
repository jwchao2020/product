"""Temporary local X11 input target. Report only expected events."""
import sys
import tkinter as tk

x, y = map(int, sys.argv[1:])
root = tk.Tk()
root.title("TailRemote X11 test")
root.geometry(f"360x240+{x-180}+{y-120}")
root.configure(bg="#ef2040")
root.attributes("-topmost", True)
original = root.winfo_pointerxy()
value = tk.StringVar()
entry = tk.Entry(root, textvariable=value)
entry.pack()
value.trace_add("write", lambda *_: print("text", flush=True) if value.get() == "A7" else None)


def click(event):
    if abs(event.x_root-x) <= 6 and abs(event.y_root-y) <= 6:
        entry.focus_force()
        root.configure(bg="#20ed40")
        print("click", flush=True)


def finish(event):
    root.event_generate("<Motion>", warp=True, x=original[0]-x+180, y=original[1]-y+120)
    root.destroy()


root.bind("<FocusIn>", lambda e: print("focus",flush=True))
root.bind("<FocusOut>", lambda e: print("blur",flush=True))
root.bind("<Button-1>", click)
root.bind("<KeyPress-A>", lambda e: print("shift-a", flush=True))
root.bind("<KeyRelease-a>", lambda e: print("release", flush=True))
root.bind("<KeyRelease-A>", lambda e: print("release", flush=True))
root.bind("<Button-5>", lambda e: print("wheel", flush=True))
root.bind("<Button-3>", lambda e: print("right", flush=True))
root.bind("<ButtonRelease-3>", finish)
root.after(15000, root.destroy)
root.mainloop()
