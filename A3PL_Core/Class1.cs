/*####################################################################################
##																					##
##		    ###	  ####    ####    ##			                                    ##
##		   ## ##     ##   ## ##   ##			                                    ##
##		  ##   ## ####    ####    ##			                                    ##
##		  #######    ##   ##      ##			                                    ##
##		  ##   ## ####    ##      ######	                                        ##
##																					##
##								A3PL Core API       								##
##								 * Author : Loïc *									##
##																					##
####################################################################################*/

using System;
using System.Collections.Generic;
using System.Collections.Specialized;
using System.IO;
using System.Net;
using System.Net.Http;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;
using System.Threading.Tasks;


class A3PL_Request
{
    public string function;
    public string argument;
    public string method;
    public bool ToArray = false;
    public HttpListenerResponse resp;
    public int id;
}

class A3PL_Core
{
    /* -- HTTP Request -- */
    public static HttpListener A3PL_API_Server = new HttpListener();
    public static string A3PL_API_IP = "*";
    public static string A3PL_API_PORT = "5080";
    public static string A3PL_API_Token = "";
    public static bool A3PL_API_closed = false;
    public static Dictionary<int, A3PL_Request> A3PL_API_WaitRespList;
    public static List<string> A3PL_API_NOTOKEN = new List<string>();

    public static string A3PL_Core_Path;
    public static string A3PL_TempFolder_Path;
    public static int A3PL_SecretKey;

    public static ExtensionCallback callback;
    public delegate int ExtensionCallback([MarshalAs(UnmanagedType.LPStr)] string name, [MarshalAs(UnmanagedType.LPStr)] string function, [MarshalAs(UnmanagedType.LPStr)] string data);
    [DllExport("RVExtensionRegisterCallback", CallingConvention = CallingConvention.Winapi)]
    public static void RVExtensionRegisterCallback([MarshalAs(UnmanagedType.FunctionPtr)] ExtensionCallback func)
    {
        callback = func;
    }

    [DllExport("RVExtensionVersion", CallingConvention = CallingConvention.Winapi)]
    public static void RvExtensionVersion(StringBuilder output, int outputSize)
    {
        LoadConfig();
        output.Append("A3PL Core API - v1.0");
    }

    [DllExport("RVExtension", CallingConvention = CallingConvention.Winapi)]
    public static async void RvExtension(StringBuilder output, int outputSize,[MarshalAs(UnmanagedType.LPStr)] string function) {
        switch (function)
        {
            case "A3PL_ClearTemp":
                A3PL_clearTempDir();
                output.Append("Temp dir clear");
                break;
            case "A3PL_API_Start":
                try
                {
                    string url = $"http://{A3PL_API_IP}:{A3PL_API_PORT}/";
                    A3PL_API_Server = new HttpListener();
                    A3PL_API_Server.Prefixes.Add(url);
                    A3PL_API_Server.Start();

                    A3PL_API_closed = false;
                    A3PL_API_WaitRespList = new Dictionary<int, A3PL_Request>();

                    output.Append("STARTED");

                    await A3PL_API_IncommingRequests();
                }
                catch (Exception e)
                {
                    output.Append($"WRITING ERROR: {e}");
                }
                break;
            case "A3PL_API_Stop":
                if (A3PL_API_Server.IsListening)
                {
                    A3PL_API_closed = true;
                    A3PL_API_Server.Close();
                    output.Append("STOPPED");
                }else
                    output.Append("NO_SERVER");
                break;
            case "A3PL_API_GetServerStatus":
                if (A3PL_API_Server.IsListening)
                    output.Append("STARTED");
                else
                    output.Append("STOPPED");
                break;
            default:
                output.Append("ERROR");
                break;
        }
    }

    [DllExport("RVExtensionArgs", CallingConvention = CallingConvention.Winapi)]
    public static int RvExtensionArgs(StringBuilder output, int outputSize,[MarshalAs(UnmanagedType.LPStr)] string function,[MarshalAs(UnmanagedType.LPArray, ArraySubType = UnmanagedType.LPStr, SizeParamIndex = 4)] string[] args, int argCount) {
        string[] newData = A3PL_convertStrings(args);
        switch (function)
        {
            case "A3PL_compileFileContent":
                if (newData.Length < 3) { output.Append("ERROR - No args");  break;}
                if (A3PL_Core_Path == null) { output.Append("ERROR - Path is not set"); break; }
                string retVal = A3PL_compilecontentFile(newData[0], newData[1], newData[2]);
                output.Append(retVal);
                break;
            case "A3PL_setCorePath":
                if (newData.Length < 1) { output.Append("ERROR - No args"); break; }
                A3PL_Core_Path = newData[0];
                output.Append("Path set to : " + newData[0]);
                break;
            case "A3PL_setSecretKey":
                if (newData.Length < 1) { output.Append("ERROR - No args"); break; }
                A3PL_SecretKey = Int32.Parse(newData[0]);
                output.Append("Secret Key updated");
                break;
            case "A3PL_test":
                if (newData.Length < 1) { output.Append("ERROR - No args"); break; }
                output.Append(newData[0]);
                break;
            case "A3PL_API_setPort":
                if (newData.Length < 1) { output.Append("ERROR"); break; }
                A3PL_API_PORT = newData[0];
                break;
            case "A3PL_API_SendResult":
                if (newData.Length < 2) { output.Append("ERROR"); break; }
                int id = Int32.Parse(newData[0]);
                string returnJS = newData[1];
                if (A3PL_API_SendResult(id, returnJS))
                    output.Append("Executed");
                else
                    output.Append("ERROR");

                break;
            case "A3PL_API_POSTRequest":
                if (newData.Length < 5) { output.Append("ERROR"); break; }
                Task.Run(() => A3PL_API_PostRequest(newData[0], newData[1], newData[2], newData[3], newData[4]));
                output.Append("Executing");
                break;
            case "A3PL_API_GETRequest":
                if (newData.Length < 5) { output.Append("ERROR"); break; }

                Task.Run(() => A3PL_API_GetRequest(newData[0], newData[1], newData[2], newData[3], newData[4]));
                output.Append("Executing");
                break;
            case "A3PL_API_SendError":
                if (newData.Length < 4) { output.Append("ERROR"); break; }
                int resId = Int32.Parse(newData[0]);
                int resStatusCode = Int32.Parse(newData[1]);
                string resDescription = newData[2];

                string retJson = "{Executed: false, Error: '" + resDescription + "'}";
                if (newData[3] == "true")
                {

                    retJson = "[['Executed',false], ['Error','" + resDescription + "']]";
                }

                if (A3PL_API_SendResult(resId, retJson, resStatusCode))
                    output.Append("Executed");
                else
                    output.Append("ERROR");
                break;
            default:
                output.Append("ERROR");
                break;
        }
        return 0;
    }
   
    public static string LoadConfig()
    {
        string strExeFilePath = System.Reflection.Assembly.GetExecutingAssembly().Location;
        string firstPath = System.IO.Path.GetDirectoryName(strExeFilePath);
        string fileName = "A3PL_conf.ini";
        string FinalPath = System.IO.Path.Combine(firstPath, fileName);

        if (!File.Exists(FinalPath))
            return "ERROR : Couldn't find config file";

        using (var streamReader = new StreamReader(FinalPath))
        {
            while (!streamReader.EndOfStream)
            {
                var activeLine = streamReader.ReadLine();
                if (activeLine == "[Core]")
                    A3PL_Core_Path = streamReader.ReadLine();
                if (activeLine == "[Temp]")
                    A3PL_TempFolder_Path = streamReader.ReadLine();
                if (activeLine == "[Secret_Key]")
                    A3PL_SecretKey = Int32.Parse(streamReader.ReadLine());
                if (activeLine == "[Port]")
                    A3PL_API_PORT = streamReader.ReadLine();
                if (activeLine == "[Token]")
                    A3PL_API_Token = streamReader.ReadLine();
                if (activeLine == "[NoToken_Functions]")
                {
                    while (true)
                    {
                        string readLine = streamReader.ReadLine();
                        if (readLine == "" || readLine == null  || readLine.StartsWith("["))
                            break;
                            
                        A3PL_API_NOTOKEN.Add(readLine);
                    }
                }
            }
        };

        return "OK";
    }

    public static string A3PL_convertString(string inputString, bool removeChar)
    {
        char[] charArray = inputString.ToCharArray();
        List<char> charList = new List<char>();
        foreach (char i in charArray)
        {
            if (removeChar && i == '`')
            {
                charList.Add('\'');
                continue;
            }

            if (i == '\"')
                continue;

            if (i == 'µ')
            {
                charList.Add('\"');
                continue;
            }

            charList.Add(i);
        }

        string activeFString = new string(charList.ToArray());
        return activeFString;
    }
    public static string[] A3PL_convertStrings(string[] inputString)
    {
        List<string> finalArray = new List<string>();
        foreach (string activeString in inputString)
        {
            string activeFString = A3PL_convertString(activeString, false);
            finalArray.Add(activeFString);
        }
        string[] finalString = finalArray.ToArray();
        return finalString;
    }

    public static void A3PL_clearTempDir()
    {
        if (!Directory.Exists(A3PL_TempFolder_Path))
            Directory.CreateDirectory(A3PL_TempFolder_Path);

        System.IO.DirectoryInfo di = new DirectoryInfo(A3PL_TempFolder_Path);

        foreach (FileInfo file in di.GetFiles())
        {
            file.Delete();
        }
    }

    public static string A3PL_compilecontentFile(string filePath, string fileName, string className)
    {
        string finalPath = A3PL_Core_Path + filePath;
        if (!File.Exists(finalPath))
            return "ERROR : File not found";

        if (!Directory.Exists(A3PL_TempFolder_Path))
            Directory.CreateDirectory(A3PL_TempFolder_Path);

        char[] arrayChar = className.ToCharArray();
        for (int i = 0; i < arrayChar.Length; i++)
        {
            char activeChar = arrayChar[i];
            int Unicode = (int)activeChar;
            Unicode = (Unicode * Unicode) + A3PL_SecretKey;
            char finalChar = (char)Unicode;
            arrayChar[i] = finalChar;
        }

        string StringRes = new string(arrayChar);
        StringRes = "private _9xDRBXxG6RP5EEYymprba3 = \""+ StringRes +"\";";

        string randomFileName = Path.GetRandomFileName();
        string newFName = $"{fileName}_{randomFileName}";
        string tempPath = Path.Combine(A3PL_TempFolder_Path, newFName);
        using (var writer = new StreamWriter(tempPath))
        using (var reader = new StreamReader(finalPath))
        {
            writer.WriteLine(StringRes);
            writer.Write(reader.ReadToEnd());
        }

        return newFName;
    }

    public static async Task A3PL_API_IncommingRequests()
    {
        while (!A3PL_API_closed)
        {
            HttpListenerContext request = await A3PL_API_Server.GetContextAsync();
            HttpListenerRequest req = request.Request;

            NameValueCollection Header = req.Headers;
            string HeaderToken = Header.Get("Token");

            HttpListenerResponse resp = request.Response;
            string Error = "Vous ne pouvez pas effectuer cela";
            string returnArray = Header.Get("ToArray"); 

            if (Header.Get("Function") == "") {
                resp.StatusCode = (int)HttpStatusCode.BadRequest;
                Error = "Vous n'avez pas fournis de fonction";
            }

            if (Header.Get("Function") == "" ||HeaderToken != A3PL_API_Token && !A3PL_API_NOTOKEN.Contains(Header.Get("Function")))
            {
                /* -- Check function -- */

                string returnJson = "{Executed: false, Error: '" + Error + "'}";

                if (returnArray == "1")
                {
                    returnJson = "[['Executed',false], ['Error','" + Error + "']]";
                }

                byte[] buffer = Encoding.UTF8.GetBytes(returnJson);
                resp.ContentLength64 = buffer.Length;
                resp.ContentType = "application/json";
                resp.StatusCode = (int)HttpStatusCode.Unauthorized;

                Stream OutputStream = resp.OutputStream;
                OutputStream.Write(buffer, 0, buffer.Length);
                OutputStream.Close();
                continue;
            }

            A3PL_Request activeReq = new A3PL_Request();
            activeReq.function = Header.Get("Function");
            activeReq.argument = Header.Get("Arguments");
            activeReq.method = req.HttpMethod;
            activeReq.resp = resp;

            if (returnArray == "1")
            {
                activeReq.ToArray = true;
            }

            Random rnd = new Random();
            int idVal = rnd.Next(0, 10000);
            activeReq.id = idVal;

            callback("A3PL_API_CallBack_NewRequest", $"{idVal}", $"[\"{activeReq.method}\", \"{activeReq.function}\", \"{activeReq.argument}\", {activeReq.ToArray}]");

            A3PL_API_WaitRespList.Add(idVal, activeReq);
            Thread.Sleep(1000);

        }
    }

    public static async void A3PL_API_PostRequest(string requestIP, string requestPort, string functionName, string arguments, string uniqueID)
    {
        try
        {
            string reqUrl = $"http://{requestIP}:{requestPort}/";
            var client = new HttpClient();
            client.DefaultRequestHeaders.Add("Token", A3PL_API_Token);
            client.DefaultRequestHeaders.Add("Function", functionName);
            client.DefaultRequestHeaders.Add("Arguments", arguments);
            var response = await client.PostAsync(reqUrl, new StringContent("{}"));
            var result = await response.Content.ReadAsStringAsync();

            callback("A3PL_API_CallBack_POST", uniqueID, result);
        }
        catch
        {
            callback("A3PL_API_CallBack_Error", uniqueID, "");
        }
    }

    public static async void A3PL_API_GetRequest(string requestIP, string requestPort, string functionName, string arguments, string uniqueID)
    {
        try
        {
            string reqUrl = $"http://{requestIP}:{requestPort}/";
            var client = new HttpClient();
            client.DefaultRequestHeaders.Add("Token", A3PL_API_Token);
            client.DefaultRequestHeaders.Add("Function", functionName);
            client.DefaultRequestHeaders.Add("Arguments", arguments);
            var response = await client.GetAsync(reqUrl);
            var result = await response.Content.ReadAsStringAsync();

            callback("A3PL_API_CallBack_GET", uniqueID, result);
        } catch
        {
            callback("A3PL_API_CallBack_Error", uniqueID, "");
        }
    }

    public static bool A3PL_API_SendResult(int id, string returnJS, int StatusCode = 200) {
        if (!A3PL_API_WaitRespList.ContainsKey(id))
            return false;

        A3PL_Request activeDict = A3PL_API_WaitRespList[id];
        A3PL_API_WaitRespList.Remove(id);

        string structuredReturn = A3PL_convertString(returnJS, true);

        try
        {
            HttpListenerResponse resp = activeDict.resp;
            byte[] buffer = Encoding.UTF8.GetBytes(structuredReturn);
            resp.ContentLength64 = buffer.Length;
            resp.ContentType = "application/json";
            resp.StatusCode = StatusCode;

            Stream OutputStream = resp.OutputStream;
            OutputStream.Write(buffer, 0, buffer.Length);
            OutputStream.Close();

            return true;
        }
        catch { return false; }
    }
}