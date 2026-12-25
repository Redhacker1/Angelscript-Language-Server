class vector3df
{
    float x;
    float y;
    float z;
    vector3df(float x = 0, float y = 0, float z = 0) {}
}

class ISceneNode
{
    void setVisible(bool value) {}
    void setParent(ISceneNode@ value) {}
}

shared class IAnimator {}

shared class AnimatorRotation : IAnimator
{
    AnimatorRotation(uint time, const vector3df &in rotation) {}
}

class AnimatorFlyStraight : IAnimator
{
    AnimatorFlyStraight(const vector3df &in start, const vector3df &in end, uint duration,
        bool loop, uint startTime, bool reverse, bool accelerate, bool decelerate) {}
}

class AnimatorFlyCircle : IAnimator
{
    AnimatorFlyCircle(uint time, const vector3df &in center, float radius, float speed,
        const vector3df &in direction) {}
}

class NativeNodeInformation
{
    int Type;
    int ID;
    ISceneNode@ Parent;
    vector3df Position;
    bool Visible;
}

class FlaceDeserializer {}
class FlaceSerializer {}

enum NodeType { Path = 1 }

namespace irrlicht::Nodes
{
    ISceneNode@ LightSceneNode(NativeNodeInformation &in info, FlaceDeserializer@ deserializer)
    {
        return null;
    }
}

class PathSceneNode : ISceneNode
{
    PathSceneNode(ISceneNode@ parent, int id) {}
    void setPosition(const vector3df &in value) {}
}

namespace IrrAPI::Time
{
    uint getVirtualTimeMS() { return 0; }
}

namespace IrrAPI::SceneSystem
{
    class SceneManager {}
}

string toString(int value) { return ""; }
void print(const string &in value) {}
