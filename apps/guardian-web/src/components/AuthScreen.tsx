import { useState } from "react";
import { Sparkles } from "lucide-react";
import { Button } from "@/components/ui/button";
import { Card, CardContent, CardDescription, CardHeader, CardTitle } from "@/components/ui/card";
import { Input } from "@/components/ui/input";
import { Label } from "@/components/ui/label";
import { Tabs, TabsContent, TabsList, TabsTrigger } from "@/components/ui/tabs";
import { apiFetch, setStoredAuth } from "@/lib/api";

interface AuthScreenProps {
  onSuccess: () => Promise<void>;
}

export function AuthScreen({ onSuccess }: AuthScreenProps) {
  const [username, setUsername] = useState("");
  const [password, setPassword] = useState("");
  const [familyName, setFamilyName] = useState("");
  const [err, setErr] = useState("");
  const [busy, setBusy] = useState(false);

  async function handleLogin(e: React.FormEvent) {
    e.preventDefault();
    setErr("");
    setBusy(true);
    try {
      const res = await apiFetch<{ token: string; family_id?: string }>("/v1/auth/login", {
        method: "POST",
        body: JSON.stringify({ username: username.trim(), password }),
      });
      setStoredAuth(res.token, res.family_id || null);
      await onSuccess();
    } catch (e) {
      setErr(e instanceof Error ? e.message : "登录失败");
    } finally {
      setBusy(false);
    }
  }

  async function handleRegister(e: React.FormEvent) {
    e.preventDefault();
    setErr("");
    setBusy(true);
    try {
      const res = await apiFetch<{ token: string; family_id?: string }>("/v1/auth/register", {
        method: "POST",
        body: JSON.stringify({
          username: username.trim(),
          password,
          family_name: familyName.trim() || `${username.trim()}的家`,
        }),
      });
      setStoredAuth(res.token, res.family_id || null);
      await onSuccess();
    } catch (e) {
      setErr(e instanceof Error ? e.message : "注册失败");
    } finally {
      setBusy(false);
    }
  }

  return (
    <div className="min-h-screen flex items-center justify-center bg-background p-4">
      <Card className="w-full max-w-sm">
        <CardHeader className="text-center items-center">
          <div className="size-10 rounded-xl bg-primary/10 text-primary flex items-center justify-center mb-1">
            <Sparkles className="size-5" />
          </div>
          <CardTitle className="text-lg">芽米 · 家长端</CardTitle>
          <CardDescription>登录或创建家庭账号，管理孩子学习与 Mosaico 桌宠</CardDescription>
        </CardHeader>
        <CardContent>
          <Tabs defaultValue="login">
            <TabsList className="grid w-full grid-cols-2">
              <TabsTrigger value="login">登录</TabsTrigger>
              <TabsTrigger value="register">注册家庭</TabsTrigger>
            </TabsList>
            <TabsContent value="login">
              <form onSubmit={handleLogin} className="flex flex-col gap-3.5">
                <div className="flex flex-col gap-1.5">
                  <Label htmlFor="l-user">账号</Label>
                  <Input
                    id="l-user"
                    value={username}
                    onChange={(e) => setUsername(e.target.value)}
                    placeholder="手机号或用户名"
                    required
                  />
                </div>
                <div className="flex flex-col gap-1.5">
                  <Label htmlFor="l-pass">密码</Label>
                  <Input
                    id="l-pass"
                    type="password"
                    value={password}
                    onChange={(e) => setPassword(e.target.value)}
                    required
                  />
                </div>
                {err && <p className="text-xs text-destructive">{err}</p>}
                <Button type="submit" disabled={busy} className="w-full">
                  {busy ? "登录中..." : "登录"}
                </Button>
              </form>
            </TabsContent>
            <TabsContent value="register">
              <form onSubmit={handleRegister} className="flex flex-col gap-3.5">
                <div className="flex flex-col gap-1.5">
                  <Label htmlFor="r-fam">家庭名称</Label>
                  <Input
                    id="r-fam"
                    value={familyName}
                    onChange={(e) => setFamilyName(e.target.value)}
                    placeholder="例如：元宝家"
                  />
                </div>
                <div className="flex flex-col gap-1.5">
                  <Label htmlFor="r-user">家长账号</Label>
                  <Input
                    id="r-user"
                    value={username}
                    onChange={(e) => setUsername(e.target.value)}
                    required
                  />
                </div>
                <div className="flex flex-col gap-1.5">
                  <Label htmlFor="r-pass">设置密码</Label>
                  <Input
                    id="r-pass"
                    type="password"
                    value={password}
                    onChange={(e) => setPassword(e.target.value)}
                    required
                  />
                </div>
                {err && <p className="text-xs text-destructive">{err}</p>}
                <Button type="submit" disabled={busy} className="w-full">
                  {busy ? "创建中..." : "创建并进入"}
                </Button>
              </form>
            </TabsContent>
          </Tabs>
        </CardContent>
      </Card>
    </div>
  );
}
