#!/usr/bin/env bash
set -euo pipefail
# Host-only preparation. No codecs, subprocesses or transcodes run on the Vita.
root=${1:?Usage: prepare-movies.sh GAME_ROOT CACHE_ROOT [FFMPEG] [MOVIE ...]}
cache=${2:?Supply a separate writable movie-cache directory}
ffmpeg_bin=${3:-ffmpeg}
shift "$(( $# >= 3 ? 3 : 2 ))"
root=$(realpath "$root")
mkdir -p "$cache"
cache=$(realpath "$cache")
case "$cache/" in "$root/"*) echo 'Cache must be outside the original game root.' >&2; exit 1;; esac
if (( $# == 0 )); then
    movies=(exposure1_3 gods monologue1 scene_moon sulfur)
else
    movies=("$@")
fi
for movie in "${movies[@]}"; do
    case "$movie" in *[!a-zA-Z0-9_-]*|'') echo "Invalid movie name: $movie" >&2; exit 1;; esac
    source_movie="$root/movies/$movie.webm"
    [[ -f "$source_movie" ]] || { echo "Missing source: $source_movie" >&2; exit 1; }
    fingerprint=$(sha256sum "$source_movie" | cut -d' ' -f1)
    if [[ -s "$cache/$movie.mp4" && -f "$cache/$movie.sha256" && $(cat "$cache/$movie.sha256") == "$fingerprint" ]]; then
        echo "Unchanged: $movie"; continue
    fi
    # Baseline H.264 L3.1: preserve the 720x480/60 Bunker 6 film, no B frames;
    # cap larger sources to the same hardware budget, retain aspect and timing.
    # AAC stereo/44100 feeds the game's existing output without resampling.
    "$ffmpeg_bin" -hide_banner -loglevel warning -y -i "$source_movie" \
        -map 0:v:0 -map '0:a:0?' \
        -vf "scale=w='min(720,iw)':h='min(480,ih)':force_original_aspect_ratio=decrease:force_divisible_by=2,setsar=1" \
        -fpsmax 60 -c:v libx264 -preset slow -crf 18 -profile:v baseline \
        -level:v 3.1 -pix_fmt yuv420p -g 120 -bf 0 \
        -c:a aac -b:a 160k -ar 44100 -ac 2 -movflags +faststart \
        -f mp4 "$cache/$movie.partial.mp4"
    mv -- "$cache/$movie.partial.mp4" "$cache/$movie.mp4"
    printf '%s\n' "$fingerprint" > "$cache/$movie.sha256"
    echo "Prepared: $cache/$movie.mp4"
done
