# Mini-UnionFS Manual Testing & Demo Guide

## 1. Setup Test Environment

```bash
mkdir -p /tmp/unionfs_demo/lower /tmp/unionfs_demo/upper /tmp/unionfs_demo/mnt
```

## 2. Populate Lower Layer (Read-only Base)

```bash
echo "Original content from lower layer" > /tmp/unionfs_demo/lower/file1.txt
echo "This will be deleted" > /tmp/unionfs_demo/lower/file_to_delete.txt
mkdir -p /tmp/unionfs_demo/lower/subdir
echo "Nested file" > /tmp/unionfs_demo/lower/subdir/nested.txt
```

## 3. Mount the Filesystem

```bash
./mini_unionfs /tmp/unionfs_demo/lower /tmp/unionfs_demo/upper /tmp/unionfs_demo/mnt
sleep 1
```

## 4. Test A: Layer Visibility

```bash
ls -la /tmp/unionfs_demo/mnt/
cat /tmp/unionfs_demo/mnt/file1.txt
cat /tmp/unionfs_demo/mnt/subdir/nested.txt
```

## 5. Test B: Copy-on-Write (CoW)

```bash
echo "Modified content" >> /tmp/unionfs_demo/mnt/file1.txt

echo "=== Mount view ==="
cat /tmp/unionfs_demo/mnt/file1.txt

echo "=== Upper layer ==="
cat /tmp/unionfs_demo/upper/file1.txt

echo "=== Lower layer ==="
cat /tmp/unionfs_demo/lower/file1.txt
```

## 6. Test C: Whiteout (Deletion)

```bash
rm /tmp/unionfs_demo/mnt/file_to_delete.txt

echo "=== Mount view ==="
ls /tmp/unionfs_demo/mnt/file_to_delete.txt

echo "=== Lower layer ==="
cat /tmp/unionfs_demo/lower/file_to_delete.txt

echo "=== Upper layer (whiteout) ==="
ls -la /tmp/unionfs_demo/upper/.wh.file_to_delete.txt
```

## 7. Test D: Create New File (Upper Layer)

```bash
echo "New content" > /tmp/unionfs_demo/mnt/new_file.txt
cat /tmp/unionfs_demo/upper/new_file.txt
```

## 8. Test E: Directory Operations

```bash
mkdir -p /tmp/unionfs_demo/mnt/new_subdir/deep
echo "Deep content" > /tmp/unionfs_demo/mnt/new_subdir/deep/file.txt

find /tmp/unionfs_demo/mnt
```

## 9. Test F: Layer Precedence

```bash
echo "Upper layer version" > /tmp/unionfs_demo/upper/file1.txt
cat /tmp/unionfs_demo/mnt/file1.txt
```

## 10. Verification Script

```bash
#!/bin/bash
echo "=== Mini-UnionFS Verification ==="

MOUNT="/tmp/unionfs_demo/mnt"
UPPER="/tmp/unionfs_demo/upper"
LOWER="/tmp/unionfs_demo/lower"

# Test 1: Lower layer visible
echo -n "✓ Lower layer visibility: "
[ -f "$MOUNT/file1.txt" ] && echo "PASS" || echo "FAIL"

# Test 2: CoW promotion
echo -n "✓ Copy-on-Write: "
[ -f "$UPPER/file1.txt" ] && echo "PASS" || echo "FAIL"

# Test 3: Whiteout marker
echo -n "✓ Whiteout mechanism: "
[ -f "$UPPER/.wh.file_to_delete.txt" ] && echo "PASS" || echo "FAIL"

# Test 4: Upper overrides lower
echo -n "✓ Layer precedence: "
grep -q "Upper layer version" "$MOUNT/file1.txt" && echo "PASS" || echo "FAIL"
```

## 11. Cleanup

```bash
fusermount -u /tmp/unionfs_demo/mnt
rm -rf /tmp/unionfs_demo
```

## 12. Demo Highlights

- **Layer stacking**: Lower files visible in mount
- **Copy-on-Write**: Modifying files creates upper copy
- **Whiteout**: Deletions create `.wh.*` markers
- **Union view**: Merged directory listing
- **Upper precedence**: Upper overrides lower