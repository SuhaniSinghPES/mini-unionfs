# Mini UnionFS (Simplified)

## Overview
This project demonstrates a simplified Union File System.

It merges:
- Lower layer (read-only)
- Upper layer (read-write)

## Features
- Merged directory view
- Upper layer priority
- Duplicate removal

## How to Run

```bash
gcc mini_unionfs.c -o mini_unionfs
mkdir lower upper
touch lower/a.txt
touch upper/b.txt
./mini_unionfs lower upper
