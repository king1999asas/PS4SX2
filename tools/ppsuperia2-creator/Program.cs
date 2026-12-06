// SPDX-License-Identifier: GPL-3.0+
// (AI-assisted) "Crear PPsuperIA2": builds PPsuperIA2.pkg on the user's PC.
//
// The kit holds PPsuperIA2's own files (app\). The main emulator is Sony's PS2 emulator, which is
// never distributed with PPsuperIA2: this tool takes it from the user's own copy of a PS2 Classics
// game for PS4 (a PKG on the PC, or the game installed on the PS4 through GoldHEN's FTP), puts it
// beside PPsuperIA2 and writes a fake PKG with LibOrbisPkg (LGPL-3.0, github.com/maxton/LibOrbisPkg).
using System;
using System.Collections.Generic;
using System.IO;
using System.IO.Compression;
using System.IO.MemoryMappedFiles;
using System.Linq;
using System.Net.Sockets;
using System.Text;
using System.Text.RegularExpressions;
using System.Windows.Forms;
using LibOrbisPkg.GP4;
using LibOrbisPkg.PFS;
using LibOrbisPkg.PKG;
using LibOrbisPkg.SFO;
using LibOrbisPkg.Util;

namespace CrearPPsuperIA2
{
	internal static class Program
	{
		const string ContentId = "UP9000-PSXP00001_00-SLUS999990000001";
		const string TitleId = "PSXP00001";
		const string Title = "PPsuperIA2";
		const string Passcode = "00000000000000000000000000000000";
		const string GameFile = "/data/PPsuperIA2/emulador/juego.txt";

		// Files of the PS2 Classics package that the emulator needs (the BIOS name comes from its config).
		static readonly string[] EmulatorFiles =
		{
			"eboot.bin", "ps2-emu-compiler.self", "sce_module/libc.prx", "sce_module/libSceFios2.prx",
			"formatted.card", "sce_discmap.plt", "config-emu-ps4.txt",
		};
		static readonly string[] SelfFiles = { "eboot.bin", "ps2-emu-compiler.self", "sce_module/libc.prx", "sce_module/libSceFios2.prx" };

		static bool s_pause = true;

		[STAThread]
		static int Main(string[] args)
		{
			Console.OutputEncoding = Encoding.UTF8;
			Console.Title = "Crear PPsuperIA2";
			string source = null, folder = null, output = null, validate = null;
			for (int i = 0; i < args.Length; i++)
			{
				switch (args[i])
				{
					case "--carpeta": folder = args[++i]; break;      // emulator files already extracted (tests)
					case "--salida": output = args[++i]; break;
					case "--validar": validate = args[++i]; break;
					case "--sin-pausa": s_pause = false; break;
					default: source = args[i]; break;                  // a PKG dropped onto the exe
				}
			}
			try
			{
				if (validate != null)
					return Validate(validate) ? 0 : 1;
				Banner();
				string baseDir = AppContext.BaseDirectory;
				string appDir = Path.Combine(baseDir, "app");
				if (!File.Exists(Path.Combine(appDir, "eboot.bin")))
					throw new Fail("Falta la carpeta \"app\" junto a este programa. Descomprime el ZIP completo y vuelve a abrirlo.");
				output ??= Path.Combine(baseDir, "PPsuperIA2.pkg");

				string work = Path.Combine(Path.GetTempPath(), "PPsuperIA2-" + Guid.NewGuid().ToString("N").Substring(0, 8));
				Directory.CreateDirectory(work);
				try
				{
					string emu = Path.Combine(work, "emulador");
					Directory.CreateDirectory(emu);
					if (folder != null)
						CopyTree(folder, emu);
					else if (source != null)
						FromPkg(source, emu);
					else
					{
						Console.WriteLine("¿Dónde está tu juego de PS2 Classics (por ejemplo Primal)?");
						Console.WriteLine();
						Console.WriteLine("  1) Tengo su archivo PKG en el PC");
						Console.WriteLine("  2) Lo tengo instalado en la PS4 (GoldHEN con FTP activo)");
						Console.WriteLine();
						string choice = Ask("Elige 1 o 2", "1");
						if (choice == "2")
							FromPs4(emu);
						else
							FromPkg(PickPkg(), emu);
					}
					string stage = Path.Combine(work, "paquete");
					Assemble(appDir, emu, stage);
					Build(stage, output);
				}
				finally
				{
					try { Directory.Delete(work, true); } catch { }
				}
				Console.WriteLine();
				Step($"Listo: {output}  ({new FileInfo(output).Length / (1024 * 1024)} MB)", ConsoleColor.Green);
				Console.WriteLine();
				Console.WriteLine("Siguiente paso: instala PPsuperIA2.pkg en tu PS4 (GoldHEN > Package Installer, o desde un USB).");
				Console.WriteLine("Después, en PPsuperIA2: Ajustes > Carpeta de juegos, y Ajustes > Emulador de PS2: PPsuperIA2.");
				Pause();
				return 0;
			}
			catch (Fail e)
			{
				Console.WriteLine();
				Step("No se pudo crear el PKG: " + e.Message, ConsoleColor.Red);
				Pause();
				return 2;
			}
			catch (Exception e)
			{
				Console.WriteLine();
				Step("Error inesperado: " + e.Message, ConsoleColor.Red);
				Console.WriteLine(e);
				Pause();
				return 3;
			}
		}

		sealed class Fail : Exception
		{
			public Fail(string message) : base(message) { }
		}

		static void Banner()
		{
			Console.ForegroundColor = ConsoleColor.Red;
			Console.WriteLine();
			Console.WriteLine("  ===============================================");
			Console.WriteLine("    PPsuperIA2  ·  Crear el PKG para tu PS4");
			Console.WriteLine("  ===============================================");
			Console.ResetColor();
			Console.WriteLine();
		}

		static void Step(string text, ConsoleColor color = ConsoleColor.Gray)
		{
			Console.ForegroundColor = color;
			Console.WriteLine("  " + text);
			Console.ResetColor();
		}

		static string Ask(string question, string fallback)
		{
			Console.Write($"  {question} [{fallback}]: ");
			string answer = Console.ReadLine()?.Trim();
			return string.IsNullOrEmpty(answer) ? fallback : answer;
		}

		static void Pause()
		{
			if (!s_pause)
				return;
			Console.WriteLine();
			Console.Write("  Pulsa una tecla para cerrar...");
			try { Console.ReadKey(true); } catch { }
		}

		static string PickPkg()
		{
			using var dialog = new OpenFileDialog
			{
				Title = "Elige el PKG de tu juego de PS2 Classics (por ejemplo Primal)",
				Filter = "PKG de PS4 (*.pkg)|*.pkg|Todos los archivos (*.*)|*.*",
			};
			if (dialog.ShowDialog() != DialogResult.OK)
				throw new Fail("no has elegido ningún PKG.");
			return dialog.FileName;
		}

		// ------------------------------------------------------------------ from a PKG on the PC
		static void FromPkg(string pkgPath, string target)
		{
			if (!File.Exists(pkgPath))
				throw new Fail("no encuentro " + pkgPath);
			Step("Leyendo " + Path.GetFileName(pkgPath) + "...");
			using var mmf = MemoryMappedFile.CreateFromFile(pkgPath, FileMode.Open, null, 0, MemoryMappedFileAccess.Read);
			Pkg pkg;
			using (var s = mmf.CreateViewStream(0, 0, MemoryMappedFileAccess.Read))
				pkg = new PkgReader(s).ReadPkg();
			Step("Juego: " + pkg.Header.content_id);
			byte[] ekpfs;
			try
			{
				ekpfs = pkg.CheckPasscode(Passcode) ? Crypto.ComputeKeys(pkg.Header.content_id, Passcode, 1) : pkg.GetEkpfs();
			}
			catch (Exception)
			{
				throw new Fail("este PKG no se puede abrir en el PC (no es una copia de seguridad / PKG falso). Usa la opción 2 con el juego instalado en la PS4.");
			}
			using var va = mmf.CreateViewAccessor((long)pkg.Header.pfs_image_offset, (long)pkg.Header.pfs_image_size, MemoryMappedFileAccess.Read);
			PfsReader inner;
			try
			{
				var outer = new PfsReader(va, pkg.Header.pfs_flags, ekpfs);
				inner = new PfsReader(new FullPfscReader(outer.GetFile("pfs_image.dat").GetView()));
			}
			catch (Exception)
			{
				throw new Fail("no se pudo leer el contenido del PKG. Usa la opción 2 con el juego instalado en la PS4.");
			}
			if (inner.GetFile("ps2-emu-compiler.self") == null)
				throw new Fail("este PKG no es un juego de PS2 Classics (no lleva el emulador de PS2).");
			var wanted = new List<string>(EmulatorFiles);
			string rom = RomName(ReadPfsText(inner, "config-emu-ps4.txt"));
			wanted.Add(rom);
			if (inner.GetURoot().GetPath("lua_include") is PfsReader.Dir lua)
				wanted.AddRange(lua.children.OfType<PfsReader.File>().Select(f => "lua_include/" + f.name));
			foreach (string name in wanted)
			{
				var file = inner.GetFile(name);
				if (file == null)
				{
					if (name == "sce_discmap.plt" || name == "formatted.card")
						continue;
					throw new Fail($"al PKG le falta {name}.");
				}
				string path = Path.Combine(target, name.Replace('/', Path.DirectorySeparatorChar));
				Directory.CreateDirectory(Path.GetDirectoryName(path));
				SaveFile(file, path);
			}
			Step($"Emulador extraído ({wanted.Count} archivos).", ConsoleColor.Green);
		}

		// (AI-assisted) Writes a file of the game's PFS image. LibOrbisPkg's File.Save stops a
		// compressed file at its compressed size; this writes all of it.
		static void SaveFile(PfsReader.File file, string path)
		{
			IMemoryReader view = file.GetView();
			if (file.size != file.compressed_size)
				view = new FullPfscReader(view);
			using var output = File.Create(path);
			byte[] buffer = new byte[0x10000];
			for (long position = 0; position < file.size;)
			{
				int count = (int)Math.Min(buffer.Length, file.size - position);
				view.Read(position, buffer, 0, count);
				output.Write(buffer, 0, count);
				position += count;
			}
		}

		// (AI-assisted) PFSC reader (compressed PFS image) that inflates every block completely.
		// LibOrbisPkg's PFSCReader calls DeflateStream.Read once per block; since .NET 6 that call can
		// return part of the block, so the rest stayed zero: Primal's PS2 BIOS came out damaged and the
		// emulator closed when opening any game (CE-34878-0).
		sealed class FullPfscReader : IMemoryReader
		{
			readonly IMemoryReader m_source;
			readonly int m_blockSize;
			readonly long m_length;
			readonly long[] m_offsets;
			readonly byte[] m_block;
			long m_loaded = -1;

			public FullPfscReader(IMemoryReader source)
			{
				m_source = source;
				byte[] header = new byte[0x30];
				source.Read(0, header, 0, header.Length);
				if (BitConverter.ToInt32(header, 0) != 0x43534650)
					throw new InvalidDataException("no es una imagen PFSC");
				m_blockSize = BitConverter.ToInt32(header, 0x0C);
				long blockSize = BitConverter.ToInt64(header, 0x10);
				long table = BitConverter.ToInt64(header, 0x18);
				m_length = BitConverter.ToInt64(header, 0x28);
				if (m_blockSize <= 0 || blockSize != m_blockSize)
					throw new InvalidDataException("imagen PFSC con un tamaño de bloque no válido");
				int blocks = (int)(m_length / blockSize);
				byte[] raw = new byte[(blocks + 1) * 8];
				source.Read(table, raw, 0, raw.Length);
				m_offsets = new long[blocks + 1];
				for (int i = 0; i <= blocks; i++)
					m_offsets[i] = BitConverter.ToInt64(raw, i * 8);
				m_block = new byte[m_blockSize];
			}

			void Load(long index)
			{
				if (index == m_loaded)
					return;
				if (index < 0 || index + 1 >= m_offsets.Length)
					throw new InvalidDataException("lectura fuera de la imagen PFSC");
				long start = m_offsets[index];
				long size = m_offsets[index + 1] - start;
				if (size == m_blockSize)
				{
					m_source.Read(start, m_block, 0, m_blockSize);
				}
				else if (size > m_blockSize)
				{
					Array.Clear(m_block, 0, m_blockSize);
				}
				else
				{
					byte[] packed = new byte[size - 2];
					m_source.Read(start + 2, packed, 0, packed.Length);
					using var inflater = new DeflateStream(new MemoryStream(packed), CompressionMode.Decompress);
					int done = 0;
					int read;
					while (done < m_blockSize && (read = inflater.Read(m_block, done, m_blockSize - done)) > 0)
						done += read;
					Array.Clear(m_block, done, m_blockSize - done);
				}
				m_loaded = index;
			}

			public void Read(long position, byte[] buffer, int offset, int count)
			{
				if (position < 0 || position + count > m_length)
					throw new InvalidDataException("lectura fuera de la imagen PFSC");
				while (count > 0)
				{
					long index = position / m_blockSize;
					int inside = (int)(position - index * m_blockSize);
					int chunk = Math.Min(count, m_blockSize - inside);
					Load(index);
					Buffer.BlockCopy(m_block, inside, buffer, offset, chunk);
					position += chunk;
					offset += chunk;
					count -= chunk;
				}
			}

			public void Dispose() => m_source.Dispose();
		}

		static string ReadPfsText(PfsReader pfs, string name)
		{
			var file = pfs.GetFile(name);
			if (file == null)
				return "";
			string tmp = Path.GetTempFileName();
			try
			{
				SaveFile(file, tmp);
				return File.ReadAllText(tmp);
			}
			finally { File.Delete(tmp); }
		}

		static string RomName(string config)
		{
			var m = Regex.Match(config ?? "", "--rom=\"?([^\"\\r\\n]+)\"?");
			return m.Success ? m.Groups[1].Value.Trim() : "PS20220WD20050620.crack";
		}

		// ------------------------------------------------------------------ from the PS4 (GoldHEN FTP)
		static void FromPs4(string target)
		{
			Console.WriteLine();
			Console.WriteLine("  Abre el juego de PS2 Classics en la PS4 y déjalo abierto mientras se copia.");
			string ip = Ask("IP de la PS4 (la ves en GoldHEN)", "192.168.1.100");
			using var ftp = new Ftp(ip, 2121);
			string app0 = null;
			foreach (string dir in ftp.ListDirs("/mnt/sandbox/pfsmnt").Where(d => d.EndsWith("-app0")))
			{
				if (ftp.Exists($"/mnt/sandbox/pfsmnt/{dir}", "ps2-emu-compiler.self"))
				{
					app0 = $"/mnt/sandbox/pfsmnt/{dir}";
					break;
				}
			}
			if (app0 == null)
				throw new Fail("no encuentro un juego de PS2 Classics abierto en la PS4. Ábrelo y vuelve a probar.");
			Step("Juego encontrado: " + app0);
			string config = Encoding.UTF8.GetString(ftp.Get($"{app0}/config-emu-ps4.txt") ?? Array.Empty<byte>());
			var wanted = new List<string>(EmulatorFiles) { RomName(config) };
			wanted.AddRange(ftp.ListFiles($"{app0}/lua_include").Select(f => "lua_include/" + f));
			bool toggled = false;
			try
			{
				foreach (string name in wanted)
				{
					byte[] data = ftp.Get($"{app0}/{name}");
					if (SelfFiles.Contains(name))
					{
						// GoldHEN decrypts executables on the fly; the package needs them as they are installed.
						for (int tries = 0; data != null && !IsSelf(data) && tries < 2; tries++)
						{
							ftp.Command("DECRYPT");
							toggled = !toggled;
							data = ftp.Get($"{app0}/{name}");
						}
						if (data != null && !IsSelf(data))
							throw new Fail("el FTP de la PS4 solo entrega " + name + " descifrado. Actualiza GoldHEN y vuelve a probar.");
					}
					if (data == null)
					{
						if (name == "sce_discmap.plt" || name == "formatted.card")
							continue;
						throw new Fail("no se pudo copiar " + name + " de la PS4.");
					}
					string path = Path.Combine(target, name.Replace('/', Path.DirectorySeparatorChar));
					Directory.CreateDirectory(Path.GetDirectoryName(path));
					File.WriteAllBytes(path, data);
					Step("  " + name);
				}
			}
			finally
			{
				if (toggled)
					ftp.Command("DECRYPT");  // leave GoldHEN's FTP as it was
			}
			Step($"Emulador copiado de la PS4 ({wanted.Count} archivos).", ConsoleColor.Green);
		}

		static bool IsSelf(byte[] data) => data.Length > 4 && data[0] == 0x4F && data[1] == 0x15 && data[2] == 0x3D && data[3] == 0x1D;

		sealed class Ftp : IDisposable
		{
			readonly string m_host;
			readonly TcpClient m_client;
			readonly System.IO.StreamReader m_reader;
			readonly StreamWriter m_writer;

			public Ftp(string host, int port)
			{
				m_host = host;
				try
				{
					m_client = new TcpClient();
					if (!m_client.ConnectAsync(host, port).Wait(8000))
						throw new Exception("tiempo agotado");
				}
				catch (Exception e)
				{
					throw new Fail($"no se pudo conectar con la PS4 en {host}:{port} ({e.GetBaseException().Message}). Comprueba la IP y que GoldHEN tenga el FTP activo.");
				}
				var stream = m_client.GetStream();
				stream.ReadTimeout = 60000;
				m_reader = new System.IO.StreamReader(stream, Encoding.ASCII);
				m_writer = new StreamWriter(stream, Encoding.ASCII) { NewLine = "\r\n", AutoFlush = true };
				Reply();
				Command("USER anonymous");
				Command("PASS anonymous");
				Command("TYPE I");
			}

			string Reply()
			{
				string line = m_reader.ReadLine() ?? "";
				string all = line;
				if (line.Length > 3 && line[3] == '-')
				{
					string code = line.Substring(0, 3);
					while ((line = m_reader.ReadLine()) != null)
					{
						all += " | " + line;
						if (line.StartsWith(code + " "))
							break;
					}
				}
				return all;
			}

			public string Command(string command)
			{
				m_writer.WriteLine(command);
				return Reply();
			}

			TcpClient Passive()
			{
				string r = Command("PASV");
				var m = Regex.Match(r, @"\((\d+),(\d+),(\d+),(\d+),(\d+),(\d+)\)");
				if (!m.Success)
					throw new Fail("respuesta FTP inesperada: " + r);
				int port = int.Parse(m.Groups[5].Value) * 256 + int.Parse(m.Groups[6].Value);
				return new TcpClient(m_host, port);
			}

			public byte[] Get(string path)
			{
				using var data = Passive();
				m_writer.WriteLine("RETR " + path);
				string r = Reply();
				if (!r.StartsWith("1"))
					return null;
				using var ms = new MemoryStream();
				data.GetStream().CopyTo(ms);
				data.Close();
				Reply();
				return ms.ToArray();
			}

			List<string> List(string path, bool dirs)
			{
				if (!Command("CWD " + path).StartsWith("2"))
					return new List<string>();
				using var data = Passive();
				m_writer.WriteLine("LIST");
				Reply();
				string text = new System.IO.StreamReader(data.GetStream()).ReadToEnd();
				data.Close();
				Reply();
				return text.Split('\n').Select(l => l.TrimEnd('\r')).Where(l => l.Length > 0 && (l[0] == 'd') == dirs && (l[0] == '-' || l[0] == 'd'))
					.Select(l => Regex.Split(l, @"\s+", RegexOptions.None).Skip(8).FirstOrDefault()).Where(n => n != null && n != "." && n != "..").ToList();
			}

			public List<string> ListDirs(string path) => List(path, true);
			public List<string> ListFiles(string path) => List(path, false);
			public bool Exists(string dir, string name) => ListFiles(dir).Contains(name);

			public void Dispose()
			{
				try { Command("QUIT"); } catch { }
				m_client?.Dispose();
			}
		}

		// ------------------------------------------------------------------ package
		static void Assemble(string appDir, string emu, string stage)
		{
			Step("Juntando PPsuperIA2 con el emulador...");
			CopyTree(appDir, stage);
			foreach (string junk in new[] { "Project.gp4", "sce_sys/keystone" })
				File.Delete(Path.Combine(stage, junk));
			string sceModule = Path.Combine(stage, "sce_module");
			if (Directory.Exists(sceModule))
				Directory.Delete(sceModule, true);
			string config = File.Exists(Path.Combine(emu, "config-emu-ps4.txt")) ? File.ReadAllText(Path.Combine(emu, "config-emu-ps4.txt")) : "";
			string rom = RomName(config);
			void Put(string from, string to)
			{
				string src = Path.Combine(emu, from.Replace('/', Path.DirectorySeparatorChar));
				if (!File.Exists(src))
					return;
				string dst = Path.Combine(stage, to.Replace('/', Path.DirectorySeparatorChar));
				Directory.CreateDirectory(Path.GetDirectoryName(dst));
				File.Copy(src, dst, true);
			}
			Put("eboot.bin", "emulador/eboot.bin");
			foreach (string name in new[] { "ps2-emu-compiler.self", "sce_module/libc.prx", "sce_module/libSceFios2.prx", "formatted.card", "sce_discmap.plt", rom })
				Put(name, name);
			string luaDir = Path.Combine(emu, "lua_include");
			if (Directory.Exists(luaDir))
				foreach (string lua in Directory.GetFiles(luaDir))
					Put("lua_include/" + Path.GetFileName(lua), "lua_include/" + Path.GetFileName(lua));
			foreach (string required in new[] { "emulador/eboot.bin", "ps2-emu-compiler.self", "sce_module/libc.prx", "sce_module/libSceFios2.prx", rom })
				if (!File.Exists(Path.Combine(stage, required.Replace('/', Path.DirectorySeparatorChar))))
					throw new Fail("falta " + required + " del juego de PS2 Classics.");
			if (!IsSelf(File.ReadAllBytes(Path.Combine(stage, "emulador", "eboot.bin"))))
				throw new Fail("el eboot.bin del juego está descifrado; hace falta tal como viene en el PKG.");

			File.WriteAllText(Path.Combine(stage, "config-emu-ps4.txt"), string.Join("\r\n", new[]
			{
				"# PPsuperIA2: emulador principal. El juego elegido en PPsuperIA2 se lee de " + GameFile,
				"--path-vmc=\"/tmp/vmc\"",
				"--config-local-lua=\"\"",
				"--ps2-title-id=SLUS-99999",
				"--max-disc-num=1",
				"--gs-uprender=2x2",
				"--gs-upscale=edgesmooth",
				"--host-audio=1",
				$"--rom=\"{rom}\"",
				"--verbose-cdvd-reads=0",
				"--host-display-mode=full",
				$"--config-opt=\"{GameFile}\"",
			}) + "\r\n", new UTF8Encoding(false));
			Directory.CreateDirectory(Path.Combine(stage, "image"));
			File.WriteAllBytes(Path.Combine(stage, "image", "disc01.iso"), PlaceholderDisc());

			string sfoPath = Path.Combine(stage, "sce_sys", "param.sfo");
			ParamSfo sfo;
			using (var f = File.OpenRead(sfoPath))
				sfo = ParamSfo.FromStream(f);
			sfo.SetValue("TITLE", SfoEntryType.Utf8, Title, 128);
			sfo.SetValue("TITLE_ID", SfoEntryType.Utf8, TitleId, 12);
			sfo.SetValue("CONTENT_ID", SfoEntryType.Utf8, ContentId, 48);
			using (var f = File.Create(sfoPath))
				sfo.Write(f);
		}

		static void Build(string stage, string output)
		{
			Step("Creando el PKG (puede tardar un minuto)...");
			var project = Gp4Project.Create(VolumeType.pkg_ps4_app);
			project.volume.Package.ContentId = ContentId;
			project.volume.Package.Passcode = Passcode;
			foreach (string file in Directory.GetFiles(stage, "*", SearchOption.AllDirectories).OrderBy(f => f, StringComparer.Ordinal))
			{
				string rel = Path.GetRelativePath(stage, file).Replace('\\', '/');
				int slash = rel.LastIndexOf('/');
				if (slash > 0)
				{
					LibOrbisPkg.GP4.Dir dir = null;
					foreach (string part in rel.Substring(0, slash).Split('/'))
						dir = project.AddDir(dir, part);
				}
				project.files.Items.Add(new Gp4File { TargetPath = rel, OrigPath = rel.Replace('/', Path.DirectorySeparatorChar) });
			}
			using (var f = File.Create(Path.Combine(stage, "Project.gp4")))
				Gp4Project.WriteTo(project, f);
			Gp4Project reloaded;
			using (var f = File.OpenRead(Path.Combine(stage, "Project.gp4")))
				reloaded = Gp4Project.ReadFrom(f);
			var props = PkgProperties.FromGp4(reloaded, stage);
			string tmp = output + ".tmp";
			new PkgBuilder(props).Write(tmp, _ => { });
			if (File.Exists(output))
				File.Delete(output);
			File.Move(tmp, output);
		}

		static bool Validate(string pkgPath)
		{
			bool ok = true;
			using var fs = File.OpenRead(pkgPath);
			var pkg = new PkgReader(fs).ReadPkg();
			foreach (var v in new PkgValidator(pkg).Validations(fs))
			{
				var result = v.Validate();
				Console.WriteLine($"{result,-6} {v.Type} {v.Name}");
				if (result == PkgValidator.ValidationResult.Fail)
					ok = false;
			}
			Console.WriteLine(ok ? "PKG OK" : "PKG con errores");
			return ok;
		}

		static void CopyTree(string from, string to)
		{
			foreach (string dir in Directory.GetDirectories(from, "*", SearchOption.AllDirectories))
				Directory.CreateDirectory(Path.Combine(to, Path.GetRelativePath(from, dir)));
			foreach (string file in Directory.GetFiles(from, "*", SearchOption.AllDirectories))
			{
				string dst = Path.Combine(to, Path.GetRelativePath(from, file));
				Directory.CreateDirectory(Path.GetDirectoryName(dst));
				File.Copy(file, dst, true);
			}
		}

		// A 1 MiB ISO 9660 image with SYSTEM.CNF and a tiny program that waits forever. The emulator
		// boots it only when PPsuperIA2 has not chosen a game yet.
		static byte[] PlaceholderDisc()
		{
			const int S = 2048, total = 512, lRoot = 20, lPathL = 18, lPathM = 19, lCnf = 21, lElf = 22;
			byte[] img = new byte[S * total];
			byte[] both16(int v) => new[] { (byte)v, (byte)(v >> 8), (byte)(v >> 8), (byte)v };
			byte[] both32(int v) => new[] { (byte)v, (byte)(v >> 8), (byte)(v >> 16), (byte)(v >> 24), (byte)(v >> 24), (byte)(v >> 16), (byte)(v >> 8), (byte)v };
			byte[] date = { 126, 12, 6, 12, 0, 0, 0 };
			byte[] DirRec(int lba, int size, byte flags, byte[] name)
			{
				int len = 33 + name.Length;
				len += len & 1;
				var r = new List<byte> { (byte)len, 0 };
				r.AddRange(both32(lba)); r.AddRange(both32(size)); r.AddRange(date);
				r.AddRange(new byte[] { flags, 0, 0 }); r.AddRange(both16(1)); r.Add((byte)name.Length); r.AddRange(name);
				while (r.Count < len) r.Add(0);
				return r.ToArray();
			}
			void Put(int lba, int offset, byte[] data) => Buffer.BlockCopy(data, 0, img, lba * S + offset, data.Length);
			byte[] A(string s, int n) => Encoding.ASCII.GetBytes(s.PadRight(n));
			byte[] cnf = Encoding.ASCII.GetBytes("BOOT2 = cdrom0:\\SLUS_999.99;1\r\nVER = 1.00\r\nVMODE = NTSC\r\n");
			var elf = new byte[0x88];
			byte[] header = { 0x7F, 0x45, 0x4C, 0x46, 1, 1, 1, 0 };
			Buffer.BlockCopy(header, 0, elf, 0, header.Length);
			void U16(int o, int v) { elf[o] = (byte)v; elf[o + 1] = (byte)(v >> 8); }
			void U32(int o, uint v) { elf[o] = (byte)v; elf[o + 1] = (byte)(v >> 8); elf[o + 2] = (byte)(v >> 16); elf[o + 3] = (byte)(v >> 24); }
			U16(16, 2); U16(18, 8); U32(20, 1); U32(24, 0x00100000); U32(28, 52); U32(36, 0x20924001);
			U16(40, 52); U16(42, 32); U16(44, 1); U16(46, 40);
			U32(52, 1); U32(56, 0x80); U32(60, 0x00100000); U32(64, 0x00100000); U32(68, 8); U32(72, 8); U32(76, 7); U32(80, 0x10);
			U32(0x80, 0x1000FFFF); U32(0x84, 0);
			var root = DirRec(lRoot, S, 2, new byte[] { 0 }).Concat(DirRec(lRoot, S, 2, new byte[] { 1 }))
				.Concat(DirRec(lElf, elf.Length, 0, Encoding.ASCII.GetBytes("SLUS_999.99;1")))
				.Concat(DirRec(lCnf, cnf.Length, 0, Encoding.ASCII.GetBytes("SYSTEM.CNF;1"))).ToArray();
			var pvd = new byte[S];
			Buffer.BlockCopy(new byte[] { 1, (byte)'C', (byte)'D', (byte)'0', (byte)'0', (byte)'1', 1, 0 }, 0, pvd, 0, 8);
			Buffer.BlockCopy(A("PLAYSTATION", 32), 0, pvd, 8, 32);
			Buffer.BlockCopy(A("PPSUPERIA2", 32), 0, pvd, 40, 32);
			Buffer.BlockCopy(both32(total), 0, pvd, 80, 8);
			Buffer.BlockCopy(both16(1), 0, pvd, 120, 4);
			Buffer.BlockCopy(both16(1), 0, pvd, 124, 4);
			Buffer.BlockCopy(both16(S), 0, pvd, 128, 4);
			Buffer.BlockCopy(both32(10), 0, pvd, 132, 8);
			Buffer.BlockCopy(BitConverter.GetBytes(lPathL), 0, pvd, 140, 4);
			Buffer.BlockCopy(new[] { (byte)0, (byte)0, (byte)0, (byte)lPathM }, 0, pvd, 148, 4);
			Buffer.BlockCopy(DirRec(lRoot, S, 2, new byte[] { 0 }), 0, pvd, 156, 34);
			for (int o = 190; o < 702; o++) pvd[o] = (byte)' ';
			Buffer.BlockCopy(A("PLAYSTATION", 128), 0, pvd, 574, 128);
			for (int o = 702; o < 813; o++) pvd[o] = (byte)' ';
			foreach (int o in new[] { 813, 830 }) Buffer.BlockCopy(Encoding.ASCII.GetBytes("2026120612000000\0"), 0, pvd, o, 17);
			foreach (int o in new[] { 847, 864 }) Buffer.BlockCopy(Encoding.ASCII.GetBytes("0000000000000000\0"), 0, pvd, o, 17);
			pvd[881] = 1;
			Put(16, 0, pvd);
			Put(17, 0, new byte[] { 0xFF, (byte)'C', (byte)'D', (byte)'0', (byte)'0', (byte)'1', 1 });
			Put(lPathL, 0, new byte[] { 1, 0, lRoot, 0, 0, 0, 1, 0, 0, 0 });
			Put(lPathM, 0, new byte[] { 1, 0, 0, 0, 0, lRoot, 0, 1, 0, 0 });
			Put(lRoot, 0, root);
			Put(lCnf, 0, cnf);
			Put(lElf, 0, elf);
			return img;
		}
	}
}
