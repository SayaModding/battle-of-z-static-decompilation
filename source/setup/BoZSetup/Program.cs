namespace BoZSetup;

static class Program
{
    [STAThread]
    static int Main(string[] args)
    {
        // Command-line forms, for testing without the window:
        //   BoZSetup --decrypt <EBOOT.BIN> <out.elf>
        if (args.Length == 3 && args[0] == "--decrypt")
        {
            File.WriteAllBytes(args[2], SelfDecrypter.Decrypt(File.ReadAllBytes(args[1])));
            return 0;
        }
        //   BoZSetup --check <root>    (system report for "Report a Problem.bat", on stdout)
        if (args.Length == 2 && args[0] == "--check")
        {
            Console.Out.Write(SystemCheck.Report(args[1]));
            return 0;
        }
        //   BoZSetup --startfail <root> <log name>    (the launcher: the game closed without showing its window)
        if (args.Length == 3 && args[0] == "--startfail")
        {
            MessageBox.Show(SystemCheck.StartFailure(args[1], args[2]), "Battle of Z didn't start",
                            MessageBoxButtons.OK, MessageBoxIcon.Warning);
            return 0;
        }
        //   BoZSetup --startfail-text <root> <log name>    (the same text on stdout, for tests)
        if (args.Length == 3 && args[0] == "--startfail-text")
        {
            Console.Out.Write(SystemCheck.StartFailure(args[1], args[2]));
            return 0;
        }
        ApplicationConfiguration.Initialize();
        Application.Run(new SetupForm(args));
        return 0;
    }
}
