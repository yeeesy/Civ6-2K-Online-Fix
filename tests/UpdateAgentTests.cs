using System;
using System.Diagnostics;
using System.IO;
using System.IO.Compression;
using System.Security.Cryptography;
using System.Text;
using System.Linq;

internal static class UpdateAgentTests {
    static void Check(bool ok,string text){Console.WriteLine((ok?"PASS: ":"FAIL: ")+text);if(!ok)throw new Exception(text);}
    static bool Reject(Action f){try{f();return false;}catch{return true;}}
    static void Put(ZipArchive z,string name,string s){using(var w=new StreamWriter(z.CreateEntry(name).Open(),new UTF8Encoding(false)))w.Write(s);}
    static string HashText(string text){using(var h=SHA256.Create())return BitConverter.ToString(h.ComputeHash(Encoding.UTF8.GetBytes(text))).Replace("-","");}
    public static int Main(){
        var t=Path.Combine(Path.GetTempPath(),"Civ6Fix-Update-Test-"+Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(t);
        try{
            var gate=@"Local\Civ6Fix-Test-"+Guid.NewGuid().ToString("N");
            using(UpdateAgent.BeginUpdate(gate)){
                Check(Reject(()=>{using(UpdateAgent.BeginUpdate(gate)){};}),"concurrent update or recovery is refused during handoff");
            }
            using(UpdateAgent.BeginUpdate(gate)){Check(true,"the next updater can start after handoff");}
            const string v="9.10.0", content="synthetic payload"; var entry="Civ6_2K_Online_Fix_"+v+"/"+UpdateAgent.Exe;
            Check(UpdateAgent.Newer(v,"9.9.0") && UpdateAgent.Newer(v,"9.10.0-rc.1") &&
                  !UpdateAgent.Newer(v,v) && !UpdateAgent.Newer("1.0.0","2.0.0") && !UpdateAgent.Stable("../9.10.0"),
                  "update comparison handles numeric versions, preview promotion, and rollback");
            var zip=Path.Combine(t,"test.zip");var sample=Path.Combine(t,"expected");
            File.WriteAllText(sample,content,new UTF8Encoding(false));
            using(var f=File.Create(zip))using(var z=new ZipArchive(f,ZipArchiveMode.Create)){
                Put(z,entry,content);Put(z,"Civ6_2K_Online_Fix_"+v+"/README.md","new documentation");
                Put(z,"Civ6_2K_Online_Fix_"+v+"/SHA256SUMS.txt",HashText(content)+"  "+UpdateAgent.Exe+"\n"+
                    HashText("new documentation")+"  README.md\n");
            }
            var body=Encoding.UTF8.GetBytes(String.Join("\n",new[]{"CIV6-UPDATE/1",UpdateAgent.Repo,v,
                new FileInfo(zip).Length.ToString(),UpdateAgent.HashFile(zip),new FileInfo(sample).Length.ToString(),UpdateAgent.HashFile(sample)}));
            using(var rsa=new RSACryptoServiceProvider(3072,new CspParameters(24){Flags=CspProviderFlags.CreateEphemeralKey})){
                rsa.PersistKeyInCsp=false;
                var sig=rsa.SignData(body,CryptoConfig.MapNameToOID("SHA256"));
                var envelope=Convert.ToBase64String(body)+"\n"+Convert.ToBase64String(sig);
                var m=UpdateAgent.Verify(envelope,v,rsa.ToXmlString(false));
                Check(Reject(()=>UpdateAgent.Verify(envelope,"9.10.1",rsa.ToXmlString(false))),"release metadata cannot be reused for another version");
                sig[2]^=0x20;
                Check(Reject(()=>UpdateAgent.Verify(Convert.ToBase64String(body)+"\n"+Convert.ToBase64String(sig),v,rsa.ToXmlString(false))),
                      "invalid update signatures are rejected");
                var outDir=Directory.CreateDirectory(Path.Combine(t,"stage")).FullName;
                var outFile=Path.Combine(outDir,"payload");
                UpdateAgent.Extract(zip,outFile,m);
                Check(File.ReadAllText(outFile)==content && !File.Exists(Path.Combine(t,"escape.txt")),"only selected verified bytes are extracted");
                Check(File.Exists(Path.Combine(outDir,"files","README.md")),"the signed update stages documentation and its complete file manifest");
                var duplicate=Path.Combine(t,"duplicate.zip");
                using(var f=File.Create(duplicate))using(var z=new ZipArchive(f,ZipArchiveMode.Create)){Put(z,entry,content);Put(z,entry,content);}
                Check(Reject(()=>UpdateAgent.Extract(duplicate,Path.Combine(t,"bad-archive"),m)),"a changed archive fails its signed hash or length");
                m.ZipHash=UpdateAgent.HashFile(duplicate);m.ZipSize=new FileInfo(duplicate).Length;
                Check(Reject(()=>UpdateAgent.Extract(duplicate,Path.Combine(t,"ambiguous"),m)),"duplicate executable entries fail closed");
            }
            var target=Path.Combine(t,"target");var incoming=Path.Combine(t,"incoming");var bak=Path.Combine(t,"backup");
            File.WriteAllText(target,"old");File.WriteAllText(incoming,"new");var old=UpdateAgent.HashFile(target);var next=UpdateAgent.HashFile(incoming);
            Check(Reject(()=>UpdateAgent.Swap(target,incoming,bak,old,next,delegate{throw new Exception("synthetic start failure");})) &&
                  UpdateAgent.HashFile(target)==old,"failed post-install validation restores the previous launcher");
            File.WriteAllText(incoming,"new");
            UpdateAgent.Swap(target,incoming,bak,old,next,delegate{});
            Check(UpdateAgent.HashFile(target)==next && UpdateAgent.HashFile(bak)==old,"successful update swaps only the target and retains matching backup");
            PackageUpdateTests.Run(t);
            return 0;
        } finally {foreach(var file in Directory.GetFiles(t,"*",SearchOption.AllDirectories)) File.Delete(file);
            foreach(var child in Directory.GetDirectories(t,"*",SearchOption.AllDirectories).OrderByDescending(x=>x.Length))Directory.Delete(child);
            Directory.Delete(t);}
    }
}
