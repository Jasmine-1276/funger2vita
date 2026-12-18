// prepare-vita-assets: one executable that prepares a funger2vita game folder
// from a user's own Fear & Hunger 2: Termina "www" folder.
//
//   prepare-vita-assets.exe [www-folder] [output-location] [--skip-dxt5]
//       Copies the game, decrypts .rpgmvp/.rpgmvo/.rpgmvm with the project's
//       own MV key, converts eligible PNGs to DXT5 (BC3) DDS files, validates
//       them, and removes the converted PNG originals. Creates
//       <output-location>\termina; nothing is ever overwritten.
//   prepare-vita-assets.exe --check <termina-folder> [--manifest NAME]
//                           [--require-movies] [--movie-cache DIR]
//   prepare-vita-assets.exe --pack <termina-folder> <output-file>
//
// Run with no arguments to be prompted for both folders.
// Written in C# 5 so the compiler shipped with Windows (.NET Framework 4.x)
// can build it; see build-prepare-vita-assets.cmd.
using System;
using System.Collections;
using System.Collections.Generic;
using System.Drawing;
using System.Drawing.Imaging;
using System.Globalization;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.RegularExpressions;
using System.Web.Script.Serialization;

public static class PrepareVitaAssets
{
    const RegexOptions CI = RegexOptions.IgnoreCase | RegexOptions.CultureInvariant;

    public static int Main(string[] args)
    {
        bool interactive = args.Length == 0;
        try {
            if (args.Length > 0 && args[0] == "--check") Check(args);
            else if (args.Length > 0 && args[0] == "--pack") Pack(args);
            else if (args.Length > 0 && (args[0] == "--help" || args[0] == "-h" || args[0] == "/?")) Usage();
            else Prepare(args);
            return Finish(interactive, 0);
        } catch (Exception error) {
            Console.Error.WriteLine("Error: " + error.Message);
            return Finish(interactive, 1);
        }
    }

    static int Finish(bool interactive, int code)
    {
        if (interactive) {
            Console.Write("Press Enter to exit.");
            Console.ReadLine();
        }
        return code;
    }

    static void Usage()
    {
        Console.WriteLine("prepare-vita-assets.exe [www-folder] [output-location] [--skip-dxt5]");
        Console.WriteLine("prepare-vita-assets.exe --check <termina-folder> [--manifest NAME] [--require-movies] [--movie-cache DIR]");
        Console.WriteLine("prepare-vita-assets.exe --pack <termina-folder> <output-file>");
    }

    static string Ask(string prompt)
    {
        Console.Write(prompt + ": ");
        string answer = Console.ReadLine();
        return answer == null ? "" : answer.Trim().Trim('"');
    }

    // ---- prepare (decrypt and copy) -------------------------------------

    static void Prepare(string[] args)
    {
        var positional = new List<string>();
        bool skipDxt5 = false;
        foreach (string arg in args) {
            if (string.Equals(arg, "--skip-dxt5", StringComparison.OrdinalIgnoreCase) ||
                string.Equals(arg, "-SkipDxt5", StringComparison.OrdinalIgnoreCase)) skipDxt5 = true;
            else positional.Add(arg);
        }
        if (positional.Count > 2) throw new ArgumentException("Too many arguments; use --help.");
        string source = positional.Count > 0 ? positional[0] : "";
        string destination = positional.Count > 1 ? positional[1] : "";
        if (string.IsNullOrWhiteSpace(source)) source = Ask("Input location of www folder");
        if (string.IsNullOrWhiteSpace(source)) throw new ArgumentException("A www folder path is required.");
        if (string.IsNullOrWhiteSpace(destination)) destination = Ask("Output location for converted folder");
        if (string.IsNullOrWhiteSpace(destination)) throw new ArgumentException("An output folder path is required.");

        if (!Directory.Exists(source)) throw new DirectoryNotFoundException("Cannot find the www folder: " + source);
        string sourceRoot = Path.GetFullPath(source).TrimEnd('\\') + "\\";
        string outputParent = Path.GetFullPath(destination);
        string destinationRoot = Path.GetFullPath(Path.Combine(outputParent, "termina")).TrimEnd('\\') + "\\";
        if (destinationRoot.StartsWith(sourceRoot, StringComparison.OrdinalIgnoreCase) ||
            sourceRoot.StartsWith(destinationRoot, StringComparison.OrdinalIgnoreCase))
            throw new ArgumentException("Choose an output folder separate from the source www folder.");
        if (Directory.Exists(destinationRoot) || File.Exists(destinationRoot.TrimEnd('\\')))
            throw new IOException("The output location already contains a termina folder; existing data will not be overwritten.");

        var system = ReadJson(Path.Combine(sourceRoot, "data/System.json")) as Dictionary<string, object>;
        object keyValue = null;
        if (system != null) system.TryGetValue("encryptionKey", out keyValue);
        string key = keyValue as string;

        Directory.CreateDirectory(destinationRoot);
        var extensions = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase) {
            { ".rpgmvp", ".png" }, { ".rpgmvo", ".ogg" }, { ".rpgmvm", ".m4a" } };
        var encrypted = new List<FileInfo>();
        var saves = new Regex(@"^(save|saves)[\\/]", CI);
        foreach (FileInfo file in VisibleFiles(new DirectoryInfo(sourceRoot), null)) {
            string relative = file.FullName.Substring(sourceRoot.Length);
            if (saves.IsMatch(relative)) continue;
            if (extensions.ContainsKey(file.Extension)) { encrypted.Add(file); continue; }
            string target = Path.Combine(destinationRoot, relative);
            Directory.CreateDirectory(Path.GetDirectoryName(target));
            File.Copy(file.FullName, target);
        }
        foreach (FileInfo file in encrypted) {
            string target = Path.ChangeExtension(
                Path.Combine(destinationRoot, file.FullName.Substring(sourceRoot.Length)),
                extensions[file.Extension]);
            if (File.Exists(target) || Directory.Exists(target)) continue; // Prefer an existing plaintext copy.
            Directory.CreateDirectory(Path.GetDirectoryName(target));
            DecryptMv(file.FullName, target, key);
        }

        string systemPath = Path.Combine(destinationRoot, "data/System.json");
        string settings = File.ReadAllText(systemPath);
        settings = Regex.Replace(settings, "(\"(?:hasEncryptedImages|hasEncryptedAudio)\"\\s*:\\s*)true\\b", "${1}false", CI);
        File.WriteAllText(systemPath, settings);
        Console.WriteLine("Prepared decrypted MV assets in " + destinationRoot);

        if (!skipDxt5 && Directory.Exists(Path.Combine(destinationRoot, "img")))
            ConvertTextures(destinationRoot);
    }

    // Matches Get-ChildItem -Recurse -File: hidden/system entries are skipped,
    // a folder's files come before its subfolders, names in ordinal order.
    static IEnumerable<FileInfo> VisibleFiles(DirectoryInfo directory, string pattern)
    {
        const FileAttributes skip = FileAttributes.Hidden | FileAttributes.System;
        var files = (pattern == null ? directory.GetFiles() : directory.GetFiles(pattern))
            .Where(f => (f.Attributes & skip) == 0)
            .OrderBy(f => f.Name, StringComparer.OrdinalIgnoreCase);
        foreach (FileInfo file in files) yield return file;
        var folders = directory.GetDirectories()
            .Where(d => (d.Attributes & skip) == 0)
            .OrderBy(d => d.Name, StringComparer.OrdinalIgnoreCase);
        foreach (DirectoryInfo folder in folders)
            foreach (FileInfo file in VisibleFiles(folder, pattern)) yield return file;
    }

    static object ReadJson(string path)
    {
        var serializer = new JavaScriptSerializer();
        serializer.MaxJsonLength = int.MaxValue;
        serializer.RecursionLimit = 1024;
        return serializer.DeserializeObject(File.ReadAllText(path, Encoding.UTF8));
    }

    public static void DecryptMv(string source, string destination, string key)
    {
        if (key == null || key.Length != 32)
            throw new InvalidDataException("System.json must supply the project's 16-byte MV key.");
        const string signature = "5250474D560000000003010000000000";
        using (var input = new BinaryReader(File.OpenRead(source))) {
            var header = input.ReadBytes(16);
            var first = input.ReadBytes(16);
            if (BitConverter.ToString(header).Replace("-", "") != signature || first.Length != 16)
                throw new InvalidDataException("Invalid RPG Maker MV header: " + source);
            for (int i = 0; i < first.Length; ++i)
                first[i] ^= Convert.ToByte(key.Substring(i * 2, 2), 16);
            using (var output = File.Open(destination, FileMode.CreateNew)) {
                output.Write(first, 0, first.Length);
                input.BaseStream.CopyTo(output);
            }
        }
    }

    // ---- convert (PNG -> DXT5) ------------------------------------------

    static void ConvertTextures(string root)
    {
        string rootPath = Path.GetFullPath(root).TrimEnd('\\') + "\\";
        // MV can change party sheets at runtime. Match actor stems and costume
        // variants as well as direct database references.
        var stems = new List<string> { "levi", "marina", "daan", "abella", "osaa", "marcoh", "karin", "olivia",
            "mercenary", "occultist", "doctor", "mechanic", "yellow_mage", "thug", "journalist", "botanist" };
        string actors = Path.Combine(rootPath, "data/Actors.json");
        if (File.Exists(actors)) {
            var list = ReadJson(actors) as object[];
            if (list != null) {
                var stemPrefix = new Regex("^.*[/\\\\]|^[!%$]+|['’]", CI);
                var trailingDigits = new Regex(@"\d+$", CI);
                foreach (object entry in list) {
                    var actor = entry as Dictionary<string, object>;
                    if (actor == null) continue;
                    foreach (string field in new[] { "characterName", "faceName", "battlerName", "name" }) {
                        object raw;
                        if (!actor.TryGetValue(field, out raw)) continue;
                        string value = raw as string;
                        if (string.IsNullOrEmpty(value)) continue;
                        string stem = trailingDigits.Replace(stemPrefix.Replace(value, "").Replace(" ", "_"), "");
                        if (stem.Length > 0) stems.Add(Regex.Escape(stem));
                    }
                }
            }
        }
        var party = new Regex("(^|[^a-z0-9])(" +
            string.Join("|", stems.Distinct(StringComparer.OrdinalIgnoreCase).OrderBy(s => s, StringComparer.OrdinalIgnoreCase)) +
            ")(?=[^a-z]|$)", CI);
        var hud = new Regex("^(hud|ui|faces?|icon|meter|ammo|number|cursor|ouijacursor|clock|gauge|menu|control|hexen|map|coin|select|character_select|stamina|portrait|status|button|inventory|health|hunger|mind|body|bar|day)([_0-9 -]|$)", CI);
        var hudSuffix = new Regex("^(actor|spice_)|_(hud|cursor|meter|gauge|icon)(_|\\d|$)", CI);
        var runSheet = new Regex("/characters/run[1-4](_[^/]*)?\\.png$", CI);
        var excludedFolder = new Regex("/(system|faces|sv_actors|SumRndmDde|hud|ui|enemies|sv_enemies|battlebacks1|battlebacks2)/", CI);
        var apostrophes = new Regex("['’]", CI);

        string indexPath = Path.Combine(rootPath, "dxt5.tsv");
        if (File.Exists(indexPath)) throw new IOException("Texture index already exists; use a fresh output folder.");
        string pendingIndex = Path.Combine(rootPath, "dxt5.tsv.tmp");
        var converted = new List<string>();
        using (var writer = new StreamWriter(File.Open(pendingIndex, FileMode.CreateNew))) {
            writer.WriteLine("source\tdds\tx\ty\twidth\theight\tstoredWidth\tstoredHeight");
            foreach (FileInfo file in VisibleFiles(new DirectoryInfo(Path.Combine(rootPath, "img")), "*.png")) {
                string relative = file.FullName.Substring(rootPath.Length).Replace('\\', '/');
                // Game::playerSprintCharacter selects these independently of Actors.json.
                if (runSheet.IsMatch(relative)) continue;
                if (excludedFolder.IsMatch(relative)) continue;
                string name = apostrophes.Replace(Path.GetFileNameWithoutExtension(file.Name), "").Replace(" ", "_");
                if (hud.IsMatch(name) || hudSuffix.IsMatch(name) || party.IsMatch(name)) continue;
                Dxt5.Encode(file.FullName, file.FullName, writer, relative);
                converted.Add(file.FullName);
            }
        }
        CheckManifest(rootPath, "dxt5.tsv.tmp", false, null);
        File.Move(pendingIndex, indexPath);
        foreach (string file in converted) File.Delete(file);
        Console.WriteLine("Converted " + converted.Count + " textures to DXT5 and removed their PNGs; excluded PNGs retained.");
    }

    // ---- check (validate the DXT5 index and DDS files) -------------------

    static void Check(string[] args)
    {
        string root = null, manifest = "dxt5.tsv", movieCache = null;
        bool requireMovies = false;
        for (int i = 1; i < args.Length; ++i) {
            if (args[i] == "--manifest" && i + 1 < args.Length) manifest = args[++i];
            else if (args[i] == "--movie-cache" && i + 1 < args.Length) movieCache = args[++i];
            else if (args[i] == "--require-movies") requireMovies = true;
            else if (root == null) root = args[i];
            else throw new ArgumentException("Unexpected argument: " + args[i]);
        }
        if (root == null) throw new ArgumentException("--check needs the termina folder.");
        if (!Directory.Exists(root)) throw new DirectoryNotFoundException("Cannot find: " + root);
        CheckManifest(Path.GetFullPath(root), manifest, requireMovies, movieCache);
    }

    class Piece { public string File; public int X, Y, W, H; }

    static void CheckManifest(string root, string manifest, bool requireMovies, string movieCache)
    {
        string rootPath = Path.GetFullPath(root).TrimEnd('\\');
        string manifestPath = Path.Combine(rootPath, manifest);
        if (!File.Exists(manifestPath)) throw new FileNotFoundException("Missing texture index: " + manifestPath);
        var groups = new Dictionary<string, List<Piece>>(StringComparer.OrdinalIgnoreCase);
        foreach (string line in File.ReadAllLines(manifestPath, Encoding.UTF8).Skip(1)) {
            if (line.Length == 0) continue;
            string[] fields = line.Split('\t');
            if (fields.Length != 8) throw new InvalidDataException("Malformed texture-index row.");
            foreach (string name in new[] { fields[0], fields[1] })
                if (!name.StartsWith("img/") || name.Contains("..") || name.Contains(":") || name.Contains("\\"))
                    throw new InvalidDataException("Invalid texture path: " + name);
            int[] n = fields.Skip(2).Select(v => int.Parse(v, CultureInfo.InvariantCulture)).ToArray();
            int x = n[0], y = n[1], w = n[2], h = n[3], pw = n[4], ph = n[5];
            if (x < 0 || y < 0 || x >= 32768 || y >= 32768 || w < 1 || h < 1 || w > 2048 || h > 2048)
                throw new InvalidDataException("Invalid dimensions: " + fields[0]);
            if (pw != Dxt5.Padded(w) || ph != Dxt5.Padded(h)) throw new InvalidDataException("Invalid texture padding: " + fields[0]);
            string path = Path.Combine(rootPath, fields[1]);
            using (var stream = File.OpenRead(path)) {
                var header = new byte[128];
                bool ok = stream.Length == 128 + (long)pw * ph && stream.Read(header, 0, 128) == 128 &&
                    Encoding.ASCII.GetString(header, 0, 4) == "DDS " &&
                    Encoding.ASCII.GetString(header, 84, 4) == "DXT5" &&
                    BitConverter.ToInt32(header, 4) == 124 && BitConverter.ToInt32(header, 76) == 32 &&
                    (BitConverter.ToInt32(header, 80) & 4) != 0 && BitConverter.ToInt32(header, 24) <= 1 &&
                    BitConverter.ToInt32(header, 28) <= 1 && BitConverter.ToInt32(header, 112) == 0 &&
                    BitConverter.ToInt32(header, 12) == ph && BitConverter.ToInt32(header, 16) == pw;
                if (!ok) throw new InvalidDataException("Invalid/truncated DDS: " + path);
            }
            List<Piece> pieces;
            if (!groups.TryGetValue(fields[0], out pieces)) groups[fields[0]] = pieces = new List<Piece>();
            pieces.Add(new Piece { File = fields[1], X = x, Y = y, W = w, H = h });
        }
        foreach (var group in groups) {
            string source = group.Key;
            if (!source.EndsWith(".png", StringComparison.OrdinalIgnoreCase)) throw new InvalidDataException("Invalid source key: " + source);
            var pieces = group.Value;
            int width = 0, height = 0;
            foreach (Piece p in pieces) { width = Math.Max(width, p.X + p.W); height = Math.Max(height, p.Y + p.H); }
            if (width > 32768 || height > 32768) throw new InvalidDataException("Oversized texture: " + source);
            if (pieces.Count != (int)(Math.Ceiling(width / 2048.0) * Math.Ceiling(height / 2048.0)))
                throw new InvalidDataException("Incomplete split grid: " + source);
            int i = 0;
            for (int y = 0; y < height; y += 2048)
            for (int x = 0; x < width; x += 2048) {
                Piece p = pieces[i++];
                string suffix = pieces.Count > 1 ? "." + x + "-" + y + ".dds" : ".dds";
                if (p.X != x || p.Y != y || p.W != Math.Min(2048, width - x) || p.H != Math.Min(2048, height - y) ||
                    !string.Equals(p.File, Path.ChangeExtension(source, suffix), StringComparison.OrdinalIgnoreCase))
                    throw new InvalidDataException("Invalid split layout: " + source);
            }
        }
        if (requireMovies) {
            if (movieCache == null) movieCache = Path.Combine(rootPath, "movie-cache");
            foreach (string name in new[] { "monologue1", "sulfur", "gods" })
                if (!File.Exists(Path.Combine(movieCache, name + ".mp4")) && !File.Exists(Path.Combine(rootPath, "movies/" + name + ".mp4")))
                    throw new FileNotFoundException("Missing day movie: " + name + ".mp4 (movie preparation is separate from texture conversion).");
        }
        Console.WriteLine("Validated " + groups.Count + " indexed textures: DDS headers, lengths and split layout.");
    }

    // ---- pack (optional single-file transport) ---------------------------

    static void Pack(string[] args)
    {
        if (args.Length != 3) throw new ArgumentException("Usage: --pack <termina-folder> <output-file>");
        string rootPath = Path.GetFullPath(args[1]);
        string index = Path.Combine(rootPath, "dxt5.tsv");
        byte[] header = File.ReadAllBytes(index);
        var rows = File.ReadAllLines(index, Encoding.UTF8).Skip(1).Where(l => l.Length > 0).Select(l => l.Split('\t')).ToList();
        var ddsPath = new Regex(@"^img/[^:\\]+\.dds$", CI);
        using (var dest = File.Open(Path.GetFullPath(args[2]), FileMode.CreateNew)) {
            dest.Write(BitConverter.GetBytes(header.Length), 0, 4);
            dest.Write(header, 0, header.Length);
            foreach (string[] row in rows) {
                string dds = row[1];
                long storedWidth = long.Parse(row[6], CultureInfo.InvariantCulture);
                long storedHeight = long.Parse(row[7], CultureInfo.InvariantCulture);
                if (!ddsPath.IsMatch(dds) || dds.Contains("../")) throw new InvalidDataException("Invalid DDS path: " + dds);
                using (var file = File.OpenRead(Path.Combine(rootPath, dds))) {
                    if (file.Length != 128 + storedWidth * storedHeight) throw new InvalidDataException("Incorrect DDS length: " + dds);
                    file.CopyTo(dest);
                }
            }
            Console.WriteLine(rows.Count + " DDS pieces, " + dest.Length + " bytes");
        }
    }
}

// DXT5 (BC3) encoder, unchanged from the former tools/VitaDxt5.cs.
public static class Dxt5
{
    // Work in BGRA byte order. Ignore invisible RGB when choosing color endpoints.
    static int Distance(byte[] p, int i, byte[] q, int j)
    {
        int b=p[i]-q[j], g=p[i+1]-q[j+1], r=p[i+2]-q[j+2];
        return b*b+g*g+r*r;
    }

    static int Farthest(byte[] p, int start)
    {
        int best=-1, index=start;
        for (int i=0; i<64; i+=4) {
            if (p[i+3]==0) continue;
            int d=Distance(p,i,p,start);
            if (d>best) { best=d; index=i; }
        }
        return index;
    }

    static int Endpoint(byte[] p, int i, byte[] palette, int j)
    {
        int b=(p[i]*31+127)/255, g=(p[i+1]*63+127)/255, r=(p[i+2]*31+127)/255;
        palette[j]=(byte)((b<<3)|(b>>2));
        palette[j+1]=(byte)((g<<2)|(g>>4));
        palette[j+2]=(byte)((r<<3)|(r>>2));
        return (r<<11)|(g<<5)|b;
    }

    static void Block(BinaryWriter output, byte[] p, byte[] palette)
    {
        int lo=255, hi=0;
        for (int i=3; i<64; i+=4) {
            lo=Math.Min(lo,p[i]); hi=Math.Max(hi,p[i]);
        }
        // BC3 indices 0,1 select max,min; indices 2..7 select interpolants.
        ulong alpha=(uint)(hi | (lo<<8));
        if (hi!=lo) {
            for (int i=0; i<16; ++i) {
                int step=((hi-p[4*i+3])*7+(hi-lo)/2)/(hi-lo);
                int index=step==0 ? 0 : step==7 ? 1 : step+1;
                alpha |= (ulong)index << (16+3*i);
            }
        }
        output.Write(alpha);
        int a=Farthest(p,Farthest(p,0)), b=Farthest(p,a);
        // Keep GXM in four-color mode; reversed endpoints can turn index 3 black.
        int first=Endpoint(p,a,palette,0), second=Endpoint(p,b,palette,3);
        if (first<second) {
            first=Endpoint(p,b,palette,0);
            second=Endpoint(p,a,palette,3);
        }
        output.Write((ushort)first);
        output.Write((ushort)second);
        for (int k=0; k<3; ++k) {
            palette[6+k]=(byte)((2*palette[k]+palette[3+k])/3);
            palette[9+k]=(byte)((palette[k]+2*palette[3+k])/3);
        }
        uint bits=0;
        for (int i=0; i<16; ++i) {
            int best=int.MaxValue, index=0;
            for (int j=0; j<4; ++j) {
                int d=Distance(p,i*4,palette,j*3);
                if (d<best) { best=d; index=j; }
            }
            bits |= (uint)index << (2*i);
        }
        output.Write(bits);
    }

    public static int Padded(int n)
    {
        int size=8;
        while (size<n) size*=2;
        return size;
    }

    public static void Encode(string source, string target, TextWriter manifest, string relative)
    {
        using (var image=new Bitmap(source)) {
            int w=image.Width, h=image.Height;
            var data=image.LockBits(new Rectangle(0,0,w,h),ImageLockMode.ReadOnly,PixelFormat.Format32bppArgb);
            var pixels=new byte[checked(w*h*4)];
            try {
                for (int y=0; y<h; ++y)
                    Marshal.Copy(IntPtr.Add(data.Scan0,y*data.Stride),pixels,y*w*4,w*4);
            } finally { image.UnlockBits(data); }
            var block=new byte[64];
            var palette=new byte[12];
            for (int top=0; top<h; top+=2048)
            for (int left=0; left<w; left+=2048) {
                int tw=Math.Min(2048,w-left), th=Math.Min(2048,h-top);
                int pw=Padded(tw), ph=Padded(th);
                string suffix=w>2048 || h>2048 ? "."+left+"-"+top+".dds" : ".dds";
                string file=Path.ChangeExtension(target,suffix);
                using (var output=new BinaryWriter(File.Open(file,FileMode.CreateNew))) {
                    var header=new int[32];
                    header[0]=0x20534444; header[1]=124; header[2]=0x81007;
                    header[3]=ph; header[4]=pw; header[5]=pw*ph;
                    header[19]=32; header[20]=4; header[21]=0x35545844; header[27]=0x1000;
                    foreach (int value in header) output.Write(value);
                    for (int y=0; y<ph; y+=4)
                    for (int x=0; x<pw; x+=4) {
                        // Extend edge pixels into padding without rescaling the source.
                        for (int row=0; row<4; ++row) {
                            int offset=((top+Math.Min(y+row,th-1))*w+left)*4;
                            if (x+4<=tw) Buffer.BlockCopy(pixels,offset+x*4,block,row*16,16);
                            else for (int col=0; col<4; ++col)
                                Buffer.BlockCopy(pixels,offset+Math.Min(x+col,tw-1)*4,block,row*16+col*4,4);
                        }
                        Block(output,block,palette);
                    }
                }
                manifest.WriteLine(String.Join("\t",relative,Path.ChangeExtension(relative,suffix),left,top,tw,th,pw,ph));
            }
        }
    }
}
