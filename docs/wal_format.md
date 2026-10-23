# WAL design (fill this in before writing code)

Answer each question in your own words. Draw the byte layout. "I don't know yet" is a valid answer; write down what would let you decide.

## 1. Record layout
- Which fields does one record have? Draw it, with byte offsets.
- How wide is each length field? What is the largest key/value you will accept, and what happens if someone passes a larger one?
- How do you encode the operation type (put vs delete)? Does a delete carry a value?
- Fixed-width or variable-length integers? Why?

## 2. Byte order
- Little- or big-endian on disk? Why does this need to be decided at all, even if you only ever run on x86?
- How will you read a multi-byte integer from a byte buffer *without* undefined behaviour? (Look up strict aliasing and alignment.)

## 3. Checksum
- Which algorithm (CRC32, CRC32C, xxHash, ...)? Why that one?
- Exactly which bytes does it cover? Does it cover the length field? What goes wrong if it doesn't?
- Where in the record does it sit, and why there?

## 4. Recovery
- Replay reaches a record whose length field says 4 KiB, but only 100 bytes remain in the file. What happened, and what should recovery do?
- Replay finds a record with a bad checksum, followed by valid records. Is that the same situation? What should recovery do?
- After recovery stops at a bad tail, what do you do with the bytes that follow it before appending new records?

## 5. Durability policy
- When exactly is a `put()` "acknowledged"? Which system call has to return first?
- `fsync` vs `fdatasync`: which do you need for appends, and why?
- When the WAL file is first created, what else must be fsynced for the file to survive a crash?
- What guarantee do you get against a process crash (`kill -9`) versus a power loss? Which one can your tests actually verify?

## 6. Known limitations (fill in as you go)
-
