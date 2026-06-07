@unsafe
func raw_wave_buffer(size: int) -> void:
    print("=== Unsafe Raw Buffer Demo ===")
    buf: *Specton = raw_alloc(size)
    i: int = 0
    while i < 4:
        buf[i] = ~{0:0.2, 5:0.6, 9:0.9}~
        i = i + 1
    print("Buffer written. Reading back:")
    print(buf[0])
    print(buf[3])
    raw_free(buf)

func main() -> void:
    raw_wave_buffer(4)
    print("Memory freed safely.")
