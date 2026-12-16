# MusicPlayer

Music Player for FreeBSD-X.

Choose the folder your music is in: its songs are there by title, album and artist. The app
may read that folder and change nothing in it; take it back in Settings > System > Folders
Apps May Read. Playlists, the queue and where you were are kept in `~/.freebsdx-music`.

| Key | |
|---|---|
| Ctrl+P, or the keyboard's play key | play, pause |
| Ctrl+Left, Ctrl+Right | the song before, the next |
| Ctrl+Up, Ctrl+Down | volume |
| Ctrl+F | find |
| Ctrl+O | open a file |
| Alt+Up, Alt+Down | move a song in the queue or a playlist |
| Delete | take it out of there |

Part of **FreeBSD-X**, a GUI platform for FreeBSD. The full workspace is a
multi-repo project assembled with the [`repo`](https://gerrit.googlesource.com/git-repo)
tool:

```sh
repo init -u https://github.com/freebsd-x/manifest.git
repo sync
```

## License

Released under the MIT License — see [LICENSE](LICENSE).
