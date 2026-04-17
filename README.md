## Mini-UnionFS Project

Rishab Shetty: PES1UG23AM918
Samarth M Bharadwaj: PES1UG23AM260
Shashank Prashanth Karajagi: PES1UG23AM283
Sanchit Etagi: PES1UG23AM268

Course: Cloud Computing
College: PES University

---

Project Description:
Mini-UnionFS is a simplified Union File System implemented using FUSE (Filesystem in Userspace).
It combines two directories:

• lower_dir (read-only layer)
• upper_dir (read-write layer)

into a single unified filesystem mounted at a specified mount point.

The system mimics Docker's layered filesystem (OverlayFS) and supports:

• Layer Stacking (upper layer overrides lower layer)
• Copy-on-Write (files copied to upper before modification)
• Whiteout mechanism (deletions handled using .wh files)
• Basic POSIX file operations

---

System Requirements:
• Linux (Ubuntu recommended)
• FUSE installed (libfuse / fuse)
• GCC compiler

Install dependencies (Ubuntu):
sudo apt update
sudo apt install fuse libfuse-dev

---

Build Instructions:
Run the following command in the project directory:

```
make
```

This will compile the mini_unionfs binary.

---

Usage:
Create required directories:

```
mkdir lower upper mnt
```

Run the filesystem:

```
./mini_unionfs lower upper mnt -f
```

The filesystem will be mounted at ./mnt

---

Example:
echo "hello" > lower/file.txt
cat mnt/file.txt        → shows "hello"

Modify file:
echo "new content" > mnt/file.txt

Result:
lower/file.txt → unchanged
upper/file.txt → modified version

---

Testing:
Run automated test script:

```
./test_unionfs.sh
```

This tests:
• Layer visibility
• Copy-on-Write
• Whiteout mechanism
• File creation and deletion
• Directory operations

---

Unmount:
To unmount the filesystem:

```
fusermount -u mnt
```

(or)

```
umount mnt
```

---

Project Structure:
• mini_unionfs.c     → Main implementation
• Makefile           → Build script
• test_unionfs.sh    → Automated test suite
• DESIGN.md          → Detailed design document

---

Limitations:
• No support for hard links
• No extended attributes (xattr)
• Basic implementation for educational purposes

---

Conclusion:
This project demonstrates how layered filesystems work internally, similar to Docker's OverlayFS.
It provides a practical understanding of Copy-on-Write and filesystem virtualization using FUSE.

---
