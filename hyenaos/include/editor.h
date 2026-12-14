#pragma once

/* Launch the full-screen text editor.
 * path : file to open ("/mnt/foo.txt", "/mnt/..." uses FAT32; "" = new buffer)
 * Blocks until the user quits (Ctrl+X).                                     */
void editor_run(const char *path);
